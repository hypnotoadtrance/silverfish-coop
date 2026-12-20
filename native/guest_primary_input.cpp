#include "guest_primary_input.hpp"
#include "anomaly_fields.hpp"
#include "campaign_npc.hpp"
#include "content_paths.hpp"
#include "host_dig.hpp"
#include "guest_drop_projection.hpp"
#include "guest_item.hpp"
#include "guest_join.hpp"
#include "guest_melee.hpp"
#include "guest_reload_input.hpp"
#include "guest_weapon_registry.hpp"
#include "host_resume.hpp"
#include "local_bridge.hpp"
#include "loot_crate_input.hpp"
#include "stock_recoil.hpp"
#include "stock_prop_motion.hpp"
#include "resident_avatar_equipment.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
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
#include <cstring>
#include <deque>
#include <format>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <DynamicOutput/DynamicOutput.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Address = std::intptr_t;
    using Guid = std::array<std::uint32_t, 4>;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto action_path = STR("/Game/Classes/Player/Player_Inputs/IA_Use_Primary.IA_Use_Primary");
    constexpr auto started_path =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Primary_K2Node_EnhancedInputActionEvent_36");
    constexpr auto completed_path =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Primary_K2Node_EnhancedInputActionEvent_37");
    constexpr auto aim_action_path = STR("/Game/Classes/Player/Player_Inputs/IA_Use_Secondary.IA_Use_Secondary");
    constexpr auto aim_started_path =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Secondary_K2Node_EnhancedInputActionEvent_33");
    constexpr auto aim_canceled_path =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Secondary_K2Node_EnhancedInputActionEvent_34");
    constexpr auto aim_completed_path =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Secondary_K2Node_EnhancedInputActionEvent_35");
    constexpr auto toggle_path = STR("/Game/Classes/Player/Player_Inputs/IA_ModeToggle.IA_ModeToggle");
    constexpr auto toggle_completed_path =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_ModeToggle_K2Node_EnhancedInputActionEvent_29");
    constexpr auto bridge_world = STR("/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P.DeadBridge_P");
    constexpr auto camera_path = STR("/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C");
    constexpr auto old_pipe_path = STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C");
    constexpr auto camera_primary_path = STR("/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C:Use_Item_Primary");
    constexpr std::string_view camera_quest = "Photo_DB_Turrets";
    constexpr std::string_view stock_photo = "stock-photo";
    constexpr auto camera_quest_name = STR("Photo_DB_Turrets");
    constexpr auto quest_struct = STR("/Game/Classes/Libraries/Structs/Quest_Struct.Quest_Struct");
    constexpr auto quest_step = STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A");
    constexpr auto quest_end = STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto item_struct = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto item_class = STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81");
    constexpr auto item_guid = STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A");
    constexpr auto item_ammo = STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788");
    constexpr auto scope_lease = std::chrono::seconds(2);
    constexpr auto receipt_lifetime = std::chrono::milliseconds(1500);
    constexpr auto release_lease = std::chrono::seconds(12);
    constexpr auto held_lease = std::chrono::seconds(8);
    constexpr auto held_edge_window = std::chrono::milliseconds(750);
    constexpr auto held_probe_period = std::chrono::milliseconds(90);
    constexpr auto held_fixture_lease = std::chrono::seconds(3);
    constexpr std::size_t receipt_limit = 8;
    constexpr std::uint64_t max_sequence = (std::uint64_t{1} << 53) - 1;

    using Equipment = silverfish::guest_weapon_profiles::Profile;
    constexpr Equipment camera{"camera", camera_path, false, 0, 0, 0.0, false, nullptr, false};
    constexpr Equipment old_pipe{"old-pipe", old_pipe_path, false, 0, 0, 0.0, false, nullptr, false};
    constexpr Equipment melee{"melee", nullptr, false, 0, 0, 0.0, false, nullptr, false};
    constexpr Equipment blowtorch{"blowtorch", STR("/Game/Classes/Equipment/Eqp_BlowTorch.Eqp_BlowTorch_C"),
                                    false, 0, 0, 0.0, false, nullptr, false};
    constexpr Equipment crowbar{"crowbar", STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Crowbar.MeleeWep_Crowbar_C"),
                                   false, 0, 0, 0.0, false, nullptr, false};
    constexpr Equipment spade{"spade", STR("/Game/Classes/Equipment/MeleeWep_Spade.MeleeWep_Spade_C"),
                              false, 0, 0, 0.0, false, nullptr, false};

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    template <typename T>
    T* input(U::UFunction* function, const U::TCHAR* name, int offset)
    {
        auto* property = field<T>(function, name);
        return property && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) &&
            property->GetOffset_Internal() == offset && offset + property->GetSize() <= function->GetParmsSize() ?
            property : nullptr;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool false_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(object, name);
        return property && !property->GetPropertyValueInContainer(object);
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool env(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 &&
            size == value.size() && value[0] == '1';
    }

    bool guest_enabled()
    {
        return env("SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_INPUT") && env("SILVERFISH_COOP_NATIVE_ZONE");
    }

    bool host_enabled()
    {
        return env("SILVERFISH_COOP_NATIVE_HOST_CAMERA_PRIMARY_INPUT") && env("SILVERFISH_COOP_NATIVE_ZONE");
    }

    bool enabled() { return host_enabled() || guest_enabled(); }

    bool held_enabled() { return guest_enabled() && env("SILVERFISH_COOP_NATIVE_GUEST_HELD_FIRE"); }

    bool fixtures(bool host)
    {
        return env("SILVERFISH_COOP_HEADLESS") &&
            env(host ? "SILVERFISH_COOP_NATIVE_FIXTURES" : "SILVERFISH_COOP_NATIVE_GUEST_PRIMARY_FIXTURES");
    }

    Address address(U::UObject* value) { return reinterpret_cast<Address>(value); }

    bool parse_guid(std::string_view text, Guid& value)
    {
        if (text.size() != 32) return false;
        for (std::size_t index = 0; index < value.size(); ++index)
        {
            const auto part = text.substr(index * 8, 8);
            for (const char c : part)
                if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
            const auto conversion = std::from_chars(part.data(), part.data() + 8, value[index], 16);
            if (conversion.ec != std::errc{} || conversion.ptr != part.data() + 8) return false;
        }
        return value != Guid{};
    }

    struct Wrapper
    {
        U::FWeakObjectPtr function{};
        U::FStructProperty* value{};
        U::FFloatProperty* elapsed{};
        U::FFloatProperty* triggered{};
        U::FObjectProperty* source{};
    };

    struct LocalPlayer
    {
        U::FWeakObjectPtr world{}, controller{}, pawn{}, local{}, instance{}, driver{}, server{};
        U::FWeakObjectPtr held{}, stock{};
        bool mirrored{};
        bool host{};
    };

    struct MappedInput
    {
        U::FWeakObjectPtr subsystem{}, query{}, key_down{};
        U::FObjectProperty* action{};
        U::FArrayProperty* keys{};
        U::FStructProperty* key{};
        U::FBoolProperty* down{};
    };

    struct Scope
    {
        LocalPlayer seat{};
        U::FWeakObjectPtr action{};
        Wrapper started{}, completed{};
        Clock::time_point expires{};
        const Equipment* item{};
        Guid guid{};
        std::string text;
        std::uint64_t generation{};
        MappedInput mapped{};
        U::FWeakObjectPtr aim_action{};
        std::array<Wrapper, 3> aim_wrappers{};
        bool aiming{};
    };

    struct CapturedPress
    {
        LocalPlayer seat{};
        U::FWeakObjectPtr action{};
        Wrapper completed{};
        Clock::time_point expires{};
        std::uint64_t generation{};
        std::uint64_t stroke{};
        bool local_melee{};
        bool fire_on_release{};
    };

    struct Receipt { std::uint64_t sequence{}; Clock::time_point expires{}; };
    struct TapReceipt : Receipt
    {
        silverfish::native_guest_item::ShotView view{};
        bool underbarrel{};
        bool local_dig{};
    };
    enum class HeldEdge { press, release, cancel };
    enum class HeldProof { none, mapped_key, edge_window, stock_melee_edges, fixture };
    enum class FixtureDispatch { none, tap, held };
    struct HeldReceipt
    {
        Receipt receipt{};
        std::uint64_t stroke{};
        HeldEdge edge{};
        std::int64_t duration_ms{};
        silverfish::native_guest_item::ShotView view{};
        bool reports_melee{};
    };
    struct HeldStroke
    {
        std::uint64_t id{};
        HeldProof proof{};
        Clock::time_point started{}, expires{}, next_probe{}, next_view{};
    };
    Scope scope;
    CapturedPress press;
    std::array<TapReceipt, receipt_limit> receipts{};
    std::size_t head{}, count{};
    std::uint64_t sequence{};
    HeldStroke held;
    std::array<HeldReceipt, receipt_limit> held_receipts{};
    std::size_t held_head{}, held_count{};
    std::uint64_t held_sequence{};
    FixtureDispatch fixture_dispatch{};
    std::atomic<std::uint64_t> generation{1};
    std::atomic<bool> installed{};
    std::atomic<bool> protect_host_camera{};
    std::array callbacks{Hook::ERROR_ID, Hook::ERROR_ID};

    bool current_player(const LocalPlayer& seat)
    {
        auto* world = seat.world.Get();
        auto* controller = seat.controller.Get();
        auto* pawn = seat.pawn.Get();
        auto* local = seat.local.Get();
        auto* instance = seat.instance.Get();
        auto* driver = seat.driver.Get();
        auto* server = seat.server.Get();
        auto* role = field<U::FByteProperty>(pawn, STR("Role"));
        if (!live(world) || !live(pawn) || !role || role->GetPropertyValueInContainer(pawn) != (seat.host ? 3 : 2) ||
            !false_field(pawn, STR("bActorIsBeingDestroyed")) || !live(controller) ||
            !false_field(controller, STR("bActorIsBeingDestroyed")) ||
            static_cast<U::AActor*>(pawn)->GetWorld() != world || static_cast<U::AActor*>(controller)->GetWorld() != world ||
            !live(local) || !live(instance) || !live(driver) ||
            object_field(pawn, STR("Controller")) != controller || object_field(controller, STR("Pawn")) != pawn ||
            object_field(controller, STR("Player")) != local || object_field(local, STR("PlayerController")) != controller ||
            object_field(world, STR("OwningGameInstance")) != instance || object_field(world, STR("NetDriver")) != driver ||
            object_field(driver, STR("World")) != world || object_field(driver, STR("ServerConnection")) != server) return false;
        if (seat.host)
        {
            auto* stock = seat.stock.Get();
            auto* controller_role = field<U::FByteProperty>(controller, STR("Role"));
            if (server || !field<U::FObjectProperty>(driver, STR("ServerConnection")) ||
                !controller_role || controller_role->GetPropertyValueInContainer(controller) != 3 ||
                instance->GetClassPrivate() != find<U::UClass>(instance_path) ||
                object_field(instance, STR("As Player FP")) != pawn || object_field(pawn, STR("As Game Instance FP")) != instance ||
                !live(stock) || stock->GetClassPrivate() != find<U::UClass>(save_path) ||
                object_field(instance, STR("SaveSlot_Ref")) != stock || object_field(pawn, STR("Save")) != stock) return false;
        }
        else if (!live(server) || object_field(server, STR("Driver")) != driver) return false;
        auto* players = field<U::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = players ? U::CastField<U::FObjectProperty>(players->GetInner()) : nullptr;
        if (!entry) return false;
        U::FScriptArrayHelper locals(players, players->ContainerPtrToValuePtr<void>(instance));
        return locals.Num() == 1 && entry->GetObjectPropertyValue(locals.GetRawPtr(0)) == local;
    }

    struct ItemRow
    {
        U::UScriptStruct* type{};
        U::FClassProperty* klass{};
        U::FStructProperty* guid{};
        U::FIntProperty* ammo{};
        std::array<U::FIntProperty*, 4> words{};

        bool bind()
        {
            type = find<U::UScriptStruct>(item_struct);
            klass = field<U::FClassProperty>(type, item_class);
            guid = field<U::FStructProperty>(type, item_guid);
            ammo = field<U::FIntProperty>(type, item_ammo);
            auto* guid_type = find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
            if (!type || !klass || !guid || guid->GetSize() != 16 || !guid_type || guid->GetStruct().Get() != guid_type) return false;
            constexpr std::array names{STR("A"), STR("B"), STR("C"), STR("D")};
            for (std::size_t i = 0; i < words.size(); ++i)
            {
                words[i] = field<U::FIntProperty>(guid_type, names[i]);
                if (!words[i] || words[i]->GetOffset_Internal() != static_cast<int>(i * sizeof(std::int32_t))) return false;
            }
            return true;
        }

        U::FArrayProperty* array(U::UObject* save, const U::TCHAR* name) const
        {
            auto* rows = field<U::FArrayProperty>(save, name);
            auto* inner = rows ? U::CastField<U::FStructProperty>(rows->GetInner()) : nullptr;
            return inner && inner->GetStruct().Get() == type ? rows : nullptr;
        }

        U::UObject* row_class(const void* row) const
        {
            return klass->GetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(row));
        }

        Guid identity(const void* row) const
        {
            const auto* raw = guid->ContainerPtrToValuePtr<void>(row);
            Guid found{};
            for (std::size_t i = 0; i < found.size(); ++i)
                found[i] = static_cast<std::uint32_t>(words[i]->GetPropertyValueInContainer(raw));
            return found;
        }
    };

    bool matching_local_item(const Scope& current, Guid* observed = nullptr)
    {
        auto* pawn = current.seat.pawn.Get();
        if (!field<U::FObjectProperty>(pawn, STR("EquipedItem")) || !field<U::FObjectProperty>(pawn, STR("HeldObject")) ||
            object_field(pawn, STR("HeldObject"))) return false;
        auto* held = object_field(pawn, STR("EquipedItem"));
        // Stock held-actor references are not replicated. An authenticated
        // server authorization can cover an otherwise empty local proxy.
        if (!current.seat.mirrored) return !observed && !current.seat.host && held == nullptr;
        if (!live(held) || held != current.seat.held.Get()) return false;
        auto* item = held->GetClassPrivate();
        const bool matches_class = current.item == &melee || (current.item == &spade ?
            silverfish::native_host_dig::stock_spade_class(item) : item == find<U::UClass>(current.item->path));
        if (!item || !matches_class ||
            object_field(held, STR("Owner")) != pawn || object_field(held, STR("Instigator")) != pawn ||
            static_cast<U::AActor*>(held)->GetWorld() != current.seat.world.Get()) return false;
        if (current.item->kind == "camera")
        {
            auto* held_by_player = field<U::FBoolProperty>(held, STR("HeldByPlayer"));
            if (!held_by_player || !held_by_player->GetPropertyValueInContainer(held) ||
                object_field(held, STR("User")) != pawn) return false;
            if (current.seat.host && !observed)
            {
                auto* lens = object_field(held, STR("SceneCaptureComponent2D"));
                auto* target = object_field(lens, STR("TextureTarget"));
                auto* fov = field<U::FFloatProperty>(lens, STR("FOVAngle"));
                if (!live(lens) || lens->GetOuterPrivate() != held ||
                    lens->GetClassPrivate() != find<U::UClass>(STR("/Script/Engine.SceneCaptureComponent2D")) ||
                    !live(target) || target != find<U::UObject>(STR("/Game/Assets/Textures/VirtualTextures/VT_Camera.VT_Camera")) ||
                    target->GetClassPrivate() != find<U::UClass>(STR("/Script/Engine.TextureRenderTarget2D")) || !fov) return false;
                const auto angle = fov->GetPropertyValueInContainer(lens);
                if (!std::isfinite(angle) || angle <= 0.0f || angle >= 179.0f) return false;
            }
        }
        auto* save = object_field(pawn, STR("Save"));
        if (!live(save) || save->GetClassPrivate() != find<U::UClass>(save_path)) return false;

        auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        ItemRow schema;
        if (!selected || !schema.bind()) return false;
        auto* rows = schema.array(save, STR("PlayerEquipment"));
        if (!rows) return false;
        U::FScriptArrayHelper items(rows, rows->ContainerPtrToValuePtr<void>(save));
        const auto index = selected->GetPropertyValueInContainer(save);
        if (index < 0 || index >= items.Num() || items.Num() > 4096) return false;
        const auto* row = items.GetRawPtr(index);
        if (schema.row_class(row) != item) return false;
        if (current.item == &old_pipe || current.item == &melee || current.item == &crowbar || current.item == &spade)
        {
            auto* amount = field<U::FIntProperty>(held, STR("Ammo"));
            auto* held_by_player = field<U::FBoolProperty>(held, STR("HeldByPlayer"));
            if (!schema.ammo || schema.ammo->GetPropertyValueInContainer(row) != -1 ||
                !amount || amount->GetPropertyValueInContainer(held) != -1 || !held_by_player ||
                !held_by_player->GetPropertyValueInContainer(held) || object_field(held, STR("User")) != pawn) return false;
        }
        const auto actual = schema.identity(row);
        if (!observed) return actual == current.guid;
        *observed = actual;
        return actual != Guid{};
    }

    bool active_photo_quest(U::UObject* save)
    {
        auto* type = find<U::UScriptStruct>(quest_struct);
        auto* map = field<U::FMapProperty>(save, STR("ActiveQuests"));
        auto* key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
        auto* row = map ? U::CastField<U::FStructProperty>(map->GetValueProp()) : nullptr;
        auto* step = field<U::FIntProperty>(type, quest_step);
        auto* final = field<U::FIntProperty>(type, quest_end);
        const U::FName id{camera_quest_name, U::FNAME_Find};
        if (!type || !key || !row || row->GetStruct().Get() != type || key->GetOffset_Internal() != 0 ||
            !step || !final || id.IsNone() || id.ToString() != camera_quest_name) return false;
        const auto layout = U::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), row->GetSize(), row->GetMinAlignment());
        if (row->GetOffset_Internal() != layout.ValueOffset) return false;
        auto* quests = map->ContainerPtrToValuePtr<U::FScriptMap>(save);
        const auto extent = quests->GetMaxIndex();
        if (quests->Num() < 1 || quests->Num() > extent || extent > 4096) return false;
        const void* matched{};
        for (int index = 0; index < extent; ++index)
        {
            if (!quests->IsValidIndex(index)) continue;
            const auto* item = quests->GetData(index, layout);
            if (!item) return false;
            if (key->GetPropertyValue(item) != id) continue;
            if (matched) return false;
            matched = row->ContainerPtrToValuePtr<void>(item);
        }
        if (!matched || final->GetPropertyValueInContainer(matched) != 3) return false;
        const auto active_step = step->GetPropertyValueInContainer(matched);
        return active_step == 1 || active_step == 2;
    }

    bool qualified(const Scope& current, Clock::time_point now)
    {
        return current.item && current.generation == generation.load(std::memory_order_acquire) &&
            now < current.expires && current_player(current.seat) && matching_local_item(current) &&
            (!current.seat.host || active_photo_quest(current.seat.stock.Get()));
    }

    bool camera_scope(U::UWorld* world, bool host)
    {
        auto* camera = find<U::UClass>(camera_path);
        auto* function = find<U::UFunction>(camera_primary_path);
        return (host ? live(world) && world->GetPathName() == bridge_world && find<U::UWorld>(bridge_world) == world
                     : silverfish::native_guest_melee::ordinary_world(world)) &&
            camera && function && function->GetOuterPrivate() == camera && function->GetNumParms() == 2 &&
            function->GetParmsSize() == 16 && !function->GetReturnProperty() &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) &&
            input<U::FBoolProperty>(function, STR("Held"), 0) &&
            input<U::FDoubleProperty>(function, STR("VarianceScaler"), 8);
    }

    bool can_act(const LocalPlayer& seat)
    {
        auto* pawn = seat.pawn.Get();
        return false_field(seat.controller.Get(), STR("Loading")) && false_field(pawn, STR("Dead")) &&
            false_field(pawn, STR("IsWeaponBlocked")) && false_field(pawn, STR("UsingItem")) &&
            false_field(pawn, STR("Reloading")) && false_field(pawn, STR("IsChangingAmmo")) &&
            false_field(pawn, STR("Speaking")) && false_field(pawn, STR("HeadUnderWater")) &&
            false_field(pawn, STR("Wep_HeldAside")) && false_field(pawn, STR("OnLadder"));
    }

    bool verifies_source(const Wrapper& wrapper, U::UObject* action, const void* arguments)
    {
        if (!arguments || !action || !wrapper.source ||
            wrapper.source->GetObjectPropertyValue(wrapper.source->ContainerPtrToValuePtr<void>(arguments)) != action)
            return false;
        const auto elapsed = wrapper.elapsed->GetPropertyValueInContainer(arguments);
        const auto triggered = wrapper.triggered->GetPropertyValueInContainer(arguments);
        return std::isfinite(elapsed) && elapsed >= 0 && std::isfinite(triggered) && triggered >= 0;
    }

    bool local_game_focused()
    {
        DWORD process{};
        const auto window = GetForegroundWindow();
        return window && GetWindowThreadProcessId(window, &process) != 0 && process == GetCurrentProcessId();
    }

    void bind_mapped_input(Scope& next)
    {
        auto* local = next.seat.local.Get();
        auto* action = next.action.Get();
        auto* type = find<U::UClass>(STR("/Script/EnhancedInput.EnhancedInputLocalPlayerSubsystem"));
        auto* interface_type = find<U::UClass>(STR("/Script/EnhancedInput.EnhancedInputSubsystemInterface"));
        auto* key_type = find<U::UScriptStruct>(STR("/Script/InputCore.Key"));
        auto* key_down = find<U::UFunction>(STR("/Script/Engine.PlayerController:IsInputKeyDown"));
        if (!local || !action || !type || !key_type || !key_down) return;
        U::UObject* subsystem{};
        U::UObjectGlobals::ForEachUObject([&](U::UObject* object, int, int) {
            if (object->GetClassPrivate() != type || object->GetOuterPrivate() != local || !live(object))
                return RC::LoopAction::Continue;
            if (subsystem)
            {
                subsystem = nullptr;
                return RC::LoopAction::Break;
            }
            subsystem = object;
            return RC::LoopAction::Continue;
        });
        if (!subsystem) return;
        auto* query = subsystem->GetFunctionByNameInChain(U::FName{STR("QueryKeysMappedToAction")});
        if (!query || (query->GetOuterPrivate() != type && query->GetOuterPrivate() != interface_type) ||
            !query->HasAnyFunctionFlags(U::FUNC_Native) || query->HasAnyFunctionFlags(U::FUNC_Net) ||
            query->GetNumParms() != 2 || query->GetParmsSize() > 128 ||
            !key_down->HasAnyFunctionFlags(U::FUNC_Native) || key_down->HasAnyFunctionFlags(U::FUNC_Net) ||
            key_down->GetNumParms() != 2 || key_down->GetParmsSize() > 128) return;
        auto* query_action = input<U::FObjectProperty>(query, STR("Action"), 0);
        auto* keys = U::CastField<U::FArrayProperty>(query->GetReturnProperty());
        auto* inner = keys ? U::CastField<U::FStructProperty>(keys->GetInner()) : nullptr;
        auto* key = input<U::FStructProperty>(key_down, STR("Key"), 0);
        auto* down = U::CastField<U::FBoolProperty>(key_down->GetReturnProperty());
        if (!query_action || query_action->GetPropertyClass().Get() != action->GetClassPrivate() ||
            !inner || inner->GetStruct().Get() != key_type || !key || key->GetStruct().Get() != key_type ||
            !down || !down->HasAnyPropertyFlags(U::CPF_ReturnParm) || !keys->HasAnyPropertyFlags(U::CPF_ReturnParm) ||
            keys->GetOffset_Internal() < query_action->GetSize() ||
            keys->GetOffset_Internal() + keys->GetSize() > query->GetParmsSize() ||
            down->GetOffset_Internal() < key->GetSize() ||
            down->GetOffset_Internal() + down->GetSize() > key_down->GetParmsSize()) return;
        next.mapped = {subsystem, query, key_down, query_action, keys, key, down};
    }

    struct ReflectedValue
    {
        U::FProperty* property;
        void* buffer;
        ReflectedValue(U::FProperty* property, void* buffer) : property(property), buffer(buffer)
        {
            property->InitializeValue_InContainer(buffer);
        }
        ~ReflectedValue() { property->DestroyValue_InContainer(buffer); }
        ReflectedValue(const ReflectedValue&) = delete;
        ReflectedValue& operator=(const ReflectedValue&) = delete;
    };

    enum class KeyState { unavailable, up, down };

    KeyState mapped_key_state(const Scope& current)
    {
        const auto& mapped = current.mapped;
        auto* subsystem = mapped.subsystem.Get();
        auto* query = static_cast<U::UFunction*>(mapped.query.Get());
        auto* key_down = static_cast<U::UFunction*>(mapped.key_down.Get());
        auto* controller = current.seat.controller.Get();
        auto* action = current.action.Get();
        if (!live(subsystem) || !live(query) || !live(key_down) || !live(controller) || !live(action) ||
            subsystem->GetOuterPrivate() != current.seat.local.Get()) return KeyState::unavailable;
        alignas(std::max_align_t) std::array<std::byte, 128> query_args{};
        ReflectedValue key_array(mapped.keys, query_args.data());
        mapped.action->SetObjectPropertyValue(mapped.action->ContainerPtrToValuePtr<void>(query_args.data()), action);
        subsystem->ProcessEvent(query, query_args.data());
        U::FScriptArrayHelper keys(mapped.keys, mapped.keys->ContainerPtrToValuePtr<void>(query_args.data()));
        if (keys.Num() < 0 || keys.Num() > 16) return KeyState::unavailable;
        for (int index = 0; index < keys.Num(); ++index)
        {
            alignas(std::max_align_t) std::array<std::byte, 128> key_args{};
            ReflectedValue key(mapped.key, key_args.data());
            mapped.key->CopyCompleteValue(mapped.key->ContainerPtrToValuePtr<void>(key_args.data()), keys.GetRawPtr(index));
            controller->ProcessEvent(key_down, key_args.data());
            if (mapped.down->GetPropertyValueInContainer(key_args.data())) return KeyState::down;
        }
        return KeyState::up;
    }

    Wrapper bind_wrapper(U::UClass* pawn, U::UObject* action, const U::TCHAR* path, std::uint8_t expected_trigger)
    {
        auto* function = find<U::UFunction>(path);
        auto* value_type = find<U::UScriptStruct>(STR("/Script/EnhancedInput.InputActionValue"));
        if (!function || function->GetOuterPrivate() != pawn || function->GetNumParms() != 4 ||
            function->GetParmsSize() != 0x30 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !value_type) return {};
        auto* binding = find<U::UObject>(
            STR("/Game/Classes/Player/Player_FP.Player_FP_C:EnhancedInputActionDelegateBinding_0"));
        auto* rows = field<U::FArrayProperty>(binding, STR("InputActionDelegateBindings"));
        auto* inner = rows ? U::CastField<U::FStructProperty>(rows->GetInner()) : nullptr;
        auto* type = find<U::UScriptStruct>(STR("/Script/EnhancedInput.BlueprintEnhancedInputActionBinding"));
        auto* name = field<U::FNameProperty>(type, STR("FunctionNameToBind"));
        auto* source = field<U::FObjectProperty>(type, STR("InputAction"));
        auto* trigger = field<U::FEnumProperty>(type, STR("TriggerEvent"));
        auto* trigger_type = find<U::UEnum>(STR("/Script/EnhancedInput.ETriggerEvent"));
        auto* trigger_value = trigger ? trigger->GetUnderlyingProperty() : nullptr;
        if (!live(binding) || binding->GetOuterPrivate() != pawn || !inner || !type || inner->GetStruct().Get() != type ||
            !name || !source || !trigger || !trigger_type || trigger->GetEnum().Get() != trigger_type ||
            !trigger_value || trigger_value->GetSize() != 1) return {};
        U::FScriptArrayHelper bindings(rows, rows->ContainerPtrToValuePtr<void>(binding));
        if (bindings.Num() < 1 || bindings.Num() > 128) return {};
        int matches = 0;
        for (int i = 0; i < bindings.Num(); ++i)
        {
            const auto* row = bindings.GetRawPtr(i);
            if (name->GetPropertyValueInContainer(row) != function->GetFName()) continue;
            if (source->GetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(row)) != action ||
                trigger_value->GetUnsignedIntPropertyValue(trigger->ContainerPtrToValuePtr<void>(row)) != expected_trigger)
                return {};
            ++matches;
        }
        if (matches != 1) return {};
        Wrapper result;
        result.value = input<U::FStructProperty>(function, STR("ActionValue"), 0);
        result.elapsed = input<U::FFloatProperty>(function, STR("ElapsedTime"), 0x20);
        result.triggered = input<U::FFloatProperty>(function, STR("TriggeredTime"), 0x24);
        result.source = input<U::FObjectProperty>(function, STR("SourceAction"), 0x28);
        if (!result.value || result.value->GetSize() != 0x20 || result.value->GetStruct().Get() != value_type ||
            !result.elapsed || !result.triggered || !result.source ||
            result.source->GetPropertyClass().Get() != action->GetClassPrivate()) return {};
        result.function = function;
        return result;
    }

    std::string_view bind_player(Scope& next, U::UObject* pawn, Address requested_controller, Address requested_world,
                                 bool equipping, Guid* observed = nullptr)
    {
        auto* pawn_type = find<U::UClass>(pawn_path);
        auto* controller_type = find<U::UClass>(controller_path);
        auto* connection_type = find<U::UClass>(STR("/Script/Engine.NetConnection"));
        auto* local_type = find<U::UClass>(STR("/Script/Engine.LocalPlayer"));
        auto* action_type = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        const bool toggle = next.item == &crowbar;
        auto* action = find<U::UObject>(toggle ? toggle_path : action_path);
        if (!pawn_type || !controller_type || !connection_type || !local_type ||
            !action_type || !live(action) || action->GetClassPrivate() != action_type)
            return "stock_guest_primary_classes_unavailable";
        if (!live(pawn) || pawn->GetClassPrivate() != pawn_type) return "stock_guest_primary_pawn_unavailable";
        auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
        auto* controller = object_field(pawn, STR("Controller"));
        auto* local = object_field(controller, STR("Player"));
        auto* driver = object_field(world, STR("NetDriver"));
        auto* server = object_field(driver, STR("ServerConnection"));
        if (address(world) != requested_world || address(controller) != requested_controller ||
            !live(controller) || controller->GetClassPrivate() != controller_type || !live(local) ||
            !local->IsA(local_type) || (next.seat.host ? server != nullptr : !live(server) || !server->IsA(connection_type)))
            return "stock_guest_primary_connection_unavailable";
        if (next.item->kind == "camera" && !camera_scope(world, next.seat.host))
            return "stock_guest_camera_primary_unqualified";
        const bool uses_melee = next.item == &old_pipe || next.item == &melee;
        if (uses_melee && (next.seat.host || !silverfish::native_guest_melee::ordinary_world(world)))
            return "stock_guest_melee_primary_unqualified";
        next.seat.pawn = pawn;
        next.seat.world = world;
        next.seat.controller = controller;
        next.seat.instance = object_field(world, STR("OwningGameInstance"));
        next.seat.local = local;
        next.seat.driver = driver;
        next.seat.server = server;
        if (next.seat.host) next.seat.stock = object_field(next.seat.instance.Get(), STR("SaveSlot_Ref"));
        auto* held = object_field(pawn, STR("EquipedItem"));
        if (next.item == &melee && held && !silverfish::native_guest_melee::ordinary_weapon(held))
            return "stock_guest_melee_equipment_unqualified";
        next.seat.mirrored = held != nullptr;
        next.seat.held = held;
        next.action = action;
        if (!current_player(next.seat) || (!equipping && !matching_local_item(next, observed)))
            return "stock_guest_primary_local_equipment_unqualified";
        if (next.seat.host && !active_photo_quest(next.seat.stock.Get())) return "stock_host_camera_quest_inactive";
        if (equipping) return {};
        if (toggle)
        {
            next.completed = bind_wrapper(pawn_type, action, toggle_completed_path, 16);
            return next.completed.function.Get() ? std::string_view{} : "stock_guest_crowbar_wrapper_unavailable";
        }
        next.started = bind_wrapper(pawn_type, action, started_path, 2);
        if (!next.started.function.Get()) return "stock_guest_primary_wrappers_unavailable";
        if (observed) return {};
        next.completed = bind_wrapper(pawn_type, action, completed_path, 16);
        if (!next.seat.host && !uses_melee && next.item != &blowtorch && next.item != &camera && next.item != &spade)
        {
            if (auto* aim = find<U::UObject>(aim_action_path); live(aim) && aim->GetClassPrivate() == action_type)
            {
                next.aim_wrappers = {bind_wrapper(pawn_type, aim, aim_started_path, 2),
                                     bind_wrapper(pawn_type, aim, aim_canceled_path, 8),
                                     bind_wrapper(pawn_type, aim, aim_completed_path, 16)};
                if (next.aim_wrappers[0].function.Get() && next.aim_wrappers[1].function.Get() &&
                    next.aim_wrappers[2].function.Get()) next.aim_action = aim;
            }
        }
        if (next.completed.function.Get() && !next.seat.host && held_enabled() &&
            silverfish::guest_weapon_profiles::stock_held_fire(next.item->kind))
            bind_mapped_input(next);
        return next.completed.function.Get() ? std::string_view{} : "stock_guest_primary_wrappers_unavailable";
    }

    std::string_view bind(Scope& next, Address requested_pawn, Address requested_controller, Address requested_world,
                          bool equipping = false)
    {
        U::UObject* pawn{};
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (address(candidate) != requested_pawn) return RC::LoopAction::Continue;
            pawn = candidate;
            return RC::LoopAction::Break;
        });
        return bind_player(next, pawn, requested_controller, requested_world, equipping);
    }

    bool available() { return installed.load(std::memory_order_acquire) && U::IsInGameThreadRaw(); }

    void discard_expired(Clock::time_point now)
    {
        while (count && now >= receipts[head].expires)
        {
            head = (head + 1) % receipt_limit;
            --count;
        }
    }

    bool scoped_held_fire()
    {
        // Keep the receipt route open after a mode change so it can drain a cancellation.
        return scope.item && !scope.seat.host && held_enabled() &&
            silverfish::guest_weapon_profiles::stock_held_fire(scope.item->kind);
    }

    bool stock_held_fire_selected()
    {
        auto* receiver = scope.seat.held.Get();
        if (!scope.seat.mirrored || !live(receiver) || object_field(receiver, STR("InputIntercept"))) return false;
        auto* selector = field<U::FBoolProperty>(receiver, STR("HasSelectFire"));
        return selector && (!selector->GetPropertyValueInContainer(receiver) ||
            false_field(receiver, STR("SemiAutoSelected")));
    }

    bool scoped_melee_edges()
    {
        return !scope.seat.host && (scope.item == &old_pipe || scope.item == &melee);
    }

    void discard_held(Clock::time_point now)
    {
        while (held_count && now >= held_receipts[held_head].receipt.expires)
        {
            held_head = (held_head + 1) % receipt_limit;
            --held_count;
        }
    }

    bool queue_held(HeldEdge edge, std::uint64_t stroke, Clock::time_point now, std::int64_t duration_ms = 0)
    {
        discard_held(now);
        if (held_count == receipt_limit || held_sequence == max_sequence) return false;
        auto& receipt = held_receipts[(held_head + held_count) % receipt_limit];
        receipt = {{++held_sequence, now + receipt_lifetime}, stroke, edge, duration_ms};
        if (edge == HeldEdge::press && scoped_held_fire())
            receipt.view = silverfish::native_guest_item::capture_shot_view(scope.seat.pawn.Get(), scope.seat.held.Get());
        ++held_count;
        return true;
    }

    void stop_held(HeldEdge edge, Clock::time_point now)
    {
        if (!held.id) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - held.started);
        const auto duration = std::clamp(elapsed, std::chrono::milliseconds{0}, std::chrono::milliseconds{9000});
        if (queue_held(edge, held.id, now, duration.count()) && press.stroke == held.id)
            held_receipts[(held_head + held_count - 1) % receipt_limit].reports_melee = press.local_melee;
        if (press.stroke == held.id && press.local_melee)
        {
            silverfish::native_guest_melee::present_local_input(press.seat.pawn.Get(), press.seat.held.Get(), false);
            press.local_melee = false;
        }
        if (edge == HeldEdge::cancel && press.stroke == held.id && press.expires > now + held_probe_period)
            press.expires = now + held_probe_period;
        held = {};
    }

    bool begin_held(Clock::time_point now)
    {
        auto proof = HeldProof::fixture;
        auto until = now + held_fixture_lease;
        if (fixture_dispatch != FixtureDispatch::held)
        {
            if (!local_game_focused()) return false;
            if (scoped_melee_edges())
            {
                // This stock Enhanced Input action has explicit Started and Completed wrappers.
                // Preserve the real edge interval rather than guessing from a platform key.
                proof = HeldProof::stock_melee_edges;
                until = now + held_lease;
            }
            else
            {
                const auto key = mapped_key_state(scope);
                if (key == KeyState::up) return false;
                proof = key == KeyState::down ? HeldProof::mapped_key : HeldProof::edge_window;
                until = now + (proof == HeldProof::mapped_key ? held_lease : held_edge_window);
            }
        }
        if (held.id || held_sequence == max_sequence || !queue_held(HeldEdge::press, held_sequence + 1, now))
            return false;
        held = {held_sequence, proof, now, until, now + held_probe_period};
        press.stroke = held.id;
        if (scoped_melee_edges() && scope.seat.mirrored)
        {
            press.local_melee = silverfish::native_guest_melee::present_local_input(
                scope.seat.pawn.Get(), scope.seat.held.Get(), true, scope.text);
            held_receipts[(held_head + held_count - 1) % receipt_limit].reports_melee = press.local_melee;
        }
        return true;
    }

    void check_held(Clock::time_point now)
    {
        if (!held.id) return;
        if (now >= held.expires || !qualified(scope, now) || !can_act(scope.seat) ||
            (scoped_held_fire() && !stock_held_fire_selected()) ||
            (held.proof != HeldProof::fixture && !local_game_focused()))
        {
            stop_held(HeldEdge::cancel, now);
            return;
        }
        if (held.proof == HeldProof::mapped_key && now >= held.next_probe)
        {
            if (mapped_key_state(scope) != KeyState::down) stop_held(HeldEdge::cancel, now);
            else held.next_probe = now + held_probe_period;
        }
    }

    bool host_shutter_candidate(U::UFunction* function)
    {
        if (!protect_host_camera.load(std::memory_order_acquire)) return false;
        static const U::FName start_name{STR("InpActEvt_IA_Use_Primary_K2Node_EnhancedInputActionEvent_36")};
        return function->GetFName() == start_name;
    }

    bool unleased_host_shutter(U::UObject* pawn, U::UFunction* function, const void* arguments)
    {
        auto* type = find<U::UClass>(pawn_path);
        if (!type || !live(pawn) || pawn->GetClassPrivate() != type || function->GetOuterPrivate() != type) return false;
        auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
        if (!live(world) || world->GetPathName() != bridge_world) return false;
        Scope local;
        local.seat.host = true;
        local.item = &camera;
        // The stock camera can still advance the objective if its display
        // lens is unsuitable for an authorized capture. Verify ownership here.
        if (!bind_player(local, pawn, address(object_field(pawn, STR("Controller"))), address(world),
                         false, &local.guid).empty()) return false;
        return function == local.started.function.Get() && verifies_source(local.started, local.action.Get(), arguments);
    }

    enum class StartedRoute { stock, block, authorized };

    constexpr StartedRoute select_started_route(bool leased, bool exact_host_shutter)
    {
        if (leased) return StartedRoute::authorized;
        return exact_host_shutter ? StartedRoute::block : StartedRoute::stock;
    }

    static_assert(select_started_route(false, false) == StartedRoute::stock);
    static_assert(select_started_route(false, true) == StartedRoute::block);
    static_assert(select_started_route(true, false) == StartedRoute::authorized);
    static_assert(select_started_route(true, true) == StartedRoute::authorized);

    void queue_tap(Clock::time_point now, U::UObject* underbarrel = nullptr)
    {
        if (sequence == max_sequence) return;
        discard_expired(now);
        if (count == receipt_limit) return;
        auto& receipt = receipts[(head + count) % receipt_limit];
        receipt = {{++sequence, now + receipt_lifetime}, {}, underbarrel != nullptr};
        if (std::ranges::find(silverfish::guest_weapon_profiles::firearms, scope.item->kind, &Equipment::kind)
            != silverfish::guest_weapon_profiles::firearms.end())
            receipt.view = silverfish::native_guest_item::capture_shot_view(scope.seat.pawn.Get(), scope.seat.held.Get(), underbarrel);
        ++count;
        if (scope.item == &spade)
            receipt.local_dig = silverfish::native_host_dig::present_guest_input(
                scope.seat.pawn.Get(), scope.seat.held.Get(), receipt.sequence);
    }

    void intercept(Iteration& iteration, U::UObject* pawn, U::UFunction* function, const void* arguments)
    {
        if (!available() || !pawn || !function || iteration.OriginalFunctionCallPrevented()) return;
        if (auto* action = scope.aim_action.Get(); pawn == scope.seat.pawn.Get() && action)
        {
            for (std::size_t i = 0; i < scope.aim_wrappers.size(); ++i)
            {
                const auto& wrapper = scope.aim_wrappers[i];
                if (wrapper.function.Get() != function) continue;
                if (verifies_source(wrapper, action, arguments))
                    scope.aiming = i == 0 && qualified(scope, Clock::now()) && can_act(scope.seat) &&
                        false_field(pawn, STR("Sprinting"));
                return;
            }
        }
        if (scope.item == &crowbar && pawn == scope.seat.pawn.Get() && function == scope.completed.function.Get())
        {
            const auto now = Clock::now();
            if (!qualified(scope, now) || !verifies_source(scope.completed, scope.action.Get(), arguments)) return;
            // A long hold controls the stock flashlight. The short release is the item action.
            const float triggered = scope.completed.triggered->GetPropertyValueInContainer(arguments);
            if (!(triggered >= 0.0f && triggered < 0.25f)) return;
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented() && can_act(scope.seat)) queue_tap(now);
            return;
        }
        const bool released = pawn == press.seat.pawn.Get() && function == press.completed.function.Get();
        const bool started = pawn == scope.seat.pawn.Get() && function == scope.started.function.Get();
        const bool host_candidate = host_shutter_candidate(function);
        if (!released && !started && !host_candidate) return;
        const auto now = Clock::now();
        const auto active_generation = generation.load(std::memory_order_acquire);
        if (released && press.generation == active_generation && now < press.expires && current_player(press.seat) &&
            verifies_source(press.completed, press.action.Get(), arguments))
        {
            auto* current = object_field(pawn, STR("EquipedItem"));
            const bool same_actor = press.seat.mirrored ? current && current == press.seat.held.Get() : !current;
            if (press.stroke != 0 && press.stroke == held.id)
                stop_held(same_actor ? HeldEdge::release : HeldEdge::cancel, now);
            const bool fire_on_release = press.fire_on_release;
            press = {};
            if (same_actor)
            {
                iteration.PreventOriginalFunctionCall();
                if (fire_on_release && iteration.OriginalFunctionCallPrevented() && qualified(scope, now) &&
                    scope.item->action_on_release && scope.seat.pawn.Get() == pawn && can_act(scope.seat) &&
                    !object_field(current, STR("InputIntercept")))
                    queue_tap(now);
            }
            return;
        }
        const bool leased = started && qualified(scope, now) && verifies_source(scope.started, scope.action.Get(), arguments);
        const auto route = select_started_route(leased, !leased && host_candidate && unleased_host_shutter(pawn, function, arguments));
        if (route == StartedRoute::stock) return;
        iteration.PreventOriginalFunctionCall();
        if (route != StartedRoute::authorized || !iteration.OriginalFunctionCallPrevented()) return;
        if (press.generation == active_generation && now < press.expires &&
            press.seat.pawn.Get() == pawn && press.seat.controller.Get() == scope.seat.controller.Get() &&
            press.seat.world.Get() == scope.seat.world.Get()) return;
        press = {scope.seat, scope.action, scope.completed, now + release_lease, active_generation};
        if (!can_act(scope.seat)) return;
        auto* receiver = scope.seat.held.Get();
        if (object_field(receiver, STR("InputIntercept")))
        {
            if (auto* child = silverfish::native_guest_item::active_loki_barrel(pawn, receiver)) queue_tap(now, child);
            return;
        }
        if (scope.item->action_on_release)
        {
            press.fire_on_release = true;
            return;
        }
        if (fixture_dispatch != FixtureDispatch::tap &&
            ((scoped_held_fire() && stock_held_fire_selected()) || scoped_melee_edges()))
        {
            begin_held(now);
            return;
        }
        queue_tap(now);
    }

    int result(const Lua& lua, bool ok, std::string_view status)
    {
        lua.set_bool(ok);
        lua.set_string(status);
        return 2;
    }

    int set_scope(const Lua& lua, bool host)
    {
        const auto size = lua.get_stack_size();
        if (!available() || (size != 5 && size != 6) || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_integer(3) || !lua.is_string(4) || !lua.is_string(5) || (size == 6 && !lua.is_string(6)))
            return result(lua, false, "native_guest_primary_exact_scope_required");
        const auto pawn = lua.get_integer();
        const auto controller = lua.get_integer();
        const auto world = lua.get_integer();
        const std::string text{lua.get_string()};
        const auto kind = lua.get_string();
        Scope next;
        next.seat.host = host;
        if (pawn <= 0 || controller <= 0 || world <= 0 || !parse_guid(text, next.guid))
            return result(lua, false, "native_guest_primary_exact_scope_required");
        if (kind == camera.kind) next.item = &camera;
        else if (kind == old_pipe.kind) next.item = &old_pipe;
        else if (kind == melee.kind) next.item = &melee;
        else if (kind == blowtorch.kind) next.item = &blowtorch;
        else if (!host && kind == crowbar.kind) next.item = &crowbar;
        else if (!host && kind == spade.kind) next.item = &spade;
        else
            for (const auto& candidate : silverfish::guest_weapon_profiles::firearms)
                if (candidate.kind == kind) next.item = &candidate;
        if (!next.item || (host && next.item->kind != "camera"))
            return result(lua, false, "native_guest_primary_weapon_unqualified");
        const auto camera_scope_id = size == 6 ? lua.get_string() : std::string_view{};
        if ((next.item->kind == "camera") != (size == 6) ||
            (size == 6 && camera_scope_id != camera_quest && (host || camera_scope_id != stock_photo)))
            return result(lua, false, "native_guest_primary_quest_scope_required");
        const auto now = Clock::now();
        if (scope.seat.host == host && scope.item == next.item && scope.guid == next.guid && address(scope.seat.pawn.Get()) == pawn &&
            address(scope.seat.controller.Get()) == controller && address(scope.seat.world.Get()) == world &&
            qualified(scope, now))
        {
            scope.expires = now + scope_lease;
            return result(lua, true, scope.seat.mirrored ? "stock_held" : "host_equipped");
        }
        scope = {};
        head = count = 0;
        held = {};
        held_head = held_count = 0;
        if (const auto failure = bind(next, pawn, controller, world); !failure.empty()) return result(lua, false, failure);
        next.expires = now + scope_lease;
        next.text = text;
        next.generation = generation.load(std::memory_order_acquire);
        scope = std::move(next);
        return result(lua, true, scope.seat.mirrored ? "stock_held" : "host_equipped");
    }

    int push_shot_view(const Lua& lua, const silverfish::native_guest_item::ShotView& view)
    {
        if (view.direction == silverfish::native_guest_item::ShotVector{}) return 0;
        for (const auto axis : view.direction) lua.set_number(axis);
        if (!view.eye || !view.target) return 3;
        for (const auto axis : *view.eye) lua.set_number(axis);
        for (const auto axis : *view.target) lua.set_number(axis);
        if (!view.muzzle) return 9;
        for (const auto axis : *view.muzzle) lua.set_number(axis);
        if (!view.contact || view.contact_actor.empty()) return 12;
        lua.set_string(view.contact_actor);
        for (const auto axis : *view.contact) lua.set_number(axis);
        return 16;
    }

    int take(const Lua& lua, bool host, bool peek = false)
    {
        if (!available() || scope.seat.host != host || !count || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto pawn = lua.get_integer();
        const auto now = Clock::now();
        if (pawn != address(scope.seat.pawn.Get()) || !qualified(scope, now)) return 0;
        discard_expired(now);
        if (!count) return 0;
        const auto advance = [] {
            head = (head + 1) % receipt_limit;
            --count;
        };
        silverfish::native_host_dig::GuestContact contact;
        using silverfish::native_host_dig::GuestContactState;
        while (count && receipts[head].local_dig)
        {
            const auto outcome = silverfish::native_host_dig::read_guest_contact(
                scope.seat.pawn.Get(), receipts[head].sequence, contact);
            if (outcome == GuestContactState::waiting) return 0;
            if (outcome == GuestContactState::found) break;
            advance();
        }
        if (!count) return 0;
        const auto& receipt = receipts[head];
        if (!receipt.local_dig && !can_act(scope.seat))
        {
            // Pending taps cannot fire when a temporary weapon lock expires.
            head = count = 0;
            return 0;
        }
        lua.set_integer(static_cast<std::int64_t>(receipt.sequence));
        lua.set_integer(pawn);
        lua.set_string(scope.text);
        lua.set_string(scope.item->kind);
        if (!host) lua.set_bool(receipt.underbarrel);
        int fields = host ? 4 : 5;
        if (receipt.local_dig)
        {
            for (const auto axis : contact.point) lua.set_number(axis);
            for (const auto axis : contact.normal) lua.set_number(axis);
            lua.set_string(contact.material);
            fields += 7;
        }
        else fields += push_shot_view(lua, receipt.view);
        if (!peek) advance();
        return fields;
    }

    int read_pump_trigger(const Lua& lua)
    {
        const auto now = Clock::now();
        auto* pawn = scope.seat.pawn.Get();
        if (!available() || scope.seat.host || !scope.item || !scope.item->single_reload ||
            !press.fire_on_release || press.seat.pawn.Get() != pawn || press.seat.held.Get() != scope.seat.held.Get() ||
            press.generation != generation.load(std::memory_order_acquire) ||
            now >= press.expires || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            lua.get_integer() != address(pawn) || !qualified(scope, now)) return 0;
        lua.set_bool(true);
        return 1;
    }

    int read_aim(const Lua& lua)
    {
        auto* pawn = scope.seat.pawn.Get();
        if (!available() || scope.seat.host || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            lua.get_integer() != address(pawn)) return 0;
        if (scope.aiming && (!qualified(scope, Clock::now()) || !can_act(scope.seat) ||
            !false_field(pawn, STR("Sprinting")))) scope.aiming = false;
        lua.set_bool(scope.aiming);
        return 1;
    }

    int take_held(const Lua& lua, bool melee_edges, bool peek = false)
    {
        if (!available() || !(melee_edges ? scoped_melee_edges() : scoped_held_fire()) ||
            lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto pawn = lua.get_integer();
        if (pawn != address(scope.seat.pawn.Get())) return 0;
        const auto now = Clock::now();
        check_held(now);
        discard_held(now);
        if (!held_count || !current_player(scope.seat)) return 0;
        const auto& event = held_receipts[held_head];
        lua.set_integer(static_cast<std::int64_t>(event.receipt.sequence));
        lua.set_integer(pawn);
        lua.set_string(scope.text);
        lua.set_string(event.edge == HeldEdge::press ? "press" : event.edge == HeldEdge::release ? "release" : "cancel");
        lua.set_integer(static_cast<std::int64_t>(event.stroke));
        if (melee_edges)
        {
            lua.set_integer(event.duration_ms);
            lua.set_bool(event.reports_melee);
        }
        const int fields = melee_edges ? 7 : 5 + push_shot_view(lua, event.view);
        if (!peek)
        {
            held_head = (held_head + 1) % receipt_limit;
            --held_count;
        }
        return fields;
    }

    int commit_guest_input(const Lua& lua)
    {
        if (!available() || scope.seat.host || lua.get_stack_size() != 3 || !lua.is_integer(1) ||
            !lua.is_integer(2) || !lua.is_string(3)) return 0;
        const auto pawn = lua.get_integer();
        const auto sequence = lua.get_integer();
        const auto channel = lua.get_string();
        bool committed = false;
        if (pawn == address(scope.seat.pawn.Get()) && sequence > 0)
        {
            const auto number = static_cast<std::uint64_t>(sequence);
            if (channel == "tap" && count && receipts[head].sequence == number)
            {
                head = (head + 1) % receipt_limit;
                --count;
                committed = true;
            }
            else if (channel == "held" && scoped_held_fire() && held_count && held_receipts[held_head].receipt.sequence == number)
            {
                held_head = (held_head + 1) % receipt_limit;
                --held_count;
                committed = true;
            }
        }
        lua.set_bool(committed);
        return 1;
    }

    int read_held(const Lua& lua)
    {
        if (!available() || !scoped_held_fire() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto pawn = lua.get_integer();
        if (pawn != address(scope.seat.pawn.Get())) return 0;
        check_held(Clock::now());
        if (!held.id) return 0;
        lua.set_integer(static_cast<std::int64_t>(held.id));
        lua.set_integer(pawn);
        lua.set_string(scope.text);
        lua.set_string(held.proof == HeldProof::mapped_key ? "mapped-key" :
            held.proof == HeldProof::edge_window ? "edge-window" : "headless-fixture");
        return 4;
    }

    int sample_held_view(const Lua& lua)
    {
        if (!available() || !scoped_held_fire() || !held.id || lua.get_stack_size() != 1 ||
            !lua.is_integer(1) || lua.get_integer() != address(scope.seat.pawn.Get())) return 0;
        const auto now = Clock::now();
        if (now < held.next_view) return 0;
        check_held(now);
        if (!held.id) return 0;
        held.next_view = now + std::chrono::milliseconds{80};
        const auto view = silverfish::native_guest_item::capture_shot_view(scope.seat.pawn.Get(), scope.seat.held.Get());
        if (view.direction == silverfish::native_guest_item::ShotVector{}) return 0;
        lua.set_integer(static_cast<std::int64_t>(held.id));
        return 1 + push_shot_view(lua, view);
    }

    int clear(bool host)
    {
        if (U::IsInGameThreadRaw() && scope.seat.host == host)
        {
            scope = {};
            head = count = 0;
            held = {};
            held_head = held_count = 0;
            // A consumed Started may still need its matching physical release.
            // This one old, exact stroke cannot enqueue another shot.
        }
        return 0;
    }

    struct FixtureMode
    {
        explicit FixtureMode(FixtureDispatch value) { fixture_dispatch = value; }
        ~FixtureMode() { fixture_dispatch = FixtureDispatch::none; }
        FixtureMode(const FixtureMode&) = delete;
        FixtureMode& operator=(const FixtureMode&) = delete;
    };

    struct ValueFactory
    {
        U::UObject* library{};
        U::UFunction* function{};
        U::FDoubleProperty* x{};
        U::FStructProperty* output{};

        bool bind(U::UObject* action, U::UScriptStruct* value_type)
        {
            library = find<U::UObject>(STR("/Script/EnhancedInput.Default__EnhancedInputLibrary"));
            function = find<U::UFunction>(STR("/Script/EnhancedInput.EnhancedInputLibrary:MakeInputActionValueOfType"));
            if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || !function ||
                function->GetOuterPrivate() != library->GetClassPrivate() || !function->HasAnyFunctionFlags(U::FUNC_Native) ||
                function->HasAnyFunctionFlags(U::FUNC_Net) || function->GetNumParms() != 5 ||
                function->GetParmsSize() != 0x40) return false;
            x = input<U::FDoubleProperty>(function, STR("X"), 0);
            output = field<U::FStructProperty>(function, STR("ReturnValue"));
            auto* type = find<U::UEnum>(STR("/Script/EnhancedInput.EInputActionValueType"));
            auto* value = input<U::FEnumProperty>(function, STR("ValueType"), 0x18);
            auto* action_value = field<U::FEnumProperty>(action, STR("ValueType"));
            auto* number = action_value ? action_value->GetUnderlyingProperty() : nullptr;
            return x && input<U::FDoubleProperty>(function, STR("Y"), 8) &&
                input<U::FDoubleProperty>(function, STR("Z"), 0x10) && type &&
                value && value->GetEnum().Get() == type && value->GetSize() == 1 &&
                action_value && action_value->GetEnum().Get() == type && number && number->GetSize() == 1 &&
                number->GetUnsignedIntPropertyValue(action_value->ContainerPtrToValuePtr<void>(action)) == 0 &&
                output && output == function->GetReturnProperty() && output->GetOffset_Internal() == 0x20 &&
                output->GetSize() == 0x20 && output->GetStruct().Get() == value_type;
        }

        void dispatch(U::UObject* pawn, U::UObject* action, const Wrapper& wrapper, bool down) const
        {
            alignas(std::max_align_t) std::array<std::byte, 0x40> packed{};
            alignas(std::max_align_t) std::array<std::byte, 0x30> input{};
            ReflectedValue generated(output, packed.data());
            ReflectedValue value(wrapper.value, input.data());
            x->SetPropertyValueInContainer(packed.data(), down ? 1.0 : 0.0);
            library->ProcessEvent(function, packed.data());
            wrapper.value->CopyCompleteValue(wrapper.value->ContainerPtrToValuePtr<void>(input.data()),
                output->ContainerPtrToValuePtr<void>(packed.data()));
            wrapper.elapsed->SetPropertyValueInContainer(input.data(), down ? 0.0f : 0.05f);
            wrapper.triggered->SetPropertyValueInContainer(input.data(), down ? 0.0f : 0.05f);
            wrapper.source->SetObjectPropertyValue(wrapper.source->ContainerPtrToValuePtr<void>(input.data()), action);
            pawn->ProcessEvent(static_cast<U::UFunction*>(wrapper.function.Get()), input.data());
        }
    };

    int probe(const Lua& lua, bool host)
    {
        const auto size = lua.get_stack_size();
        if (!available() || scope.seat.host != host || !fixtures(host) || (size != 1 && size != 2) ||
            !lua.is_integer(1) || (size == 2 && !lua.is_string(2)))
            return result(lua, false, "native_guest_primary_fixture_unavailable");
        const auto edge = size == 2 ? lua.get_string(2) : std::string_view{};
        if (size == 2 && (host || !scope.item || !scope.item->single_reload || (edge != "press" && edge != "release")))
            return result(lua, false, "native_guest_primary_fixture_unavailable");
        const auto now = Clock::now();
        auto* pawn = scope.seat.pawn.Get();
        auto* action = scope.action.Get();
        if (lua.get_integer(1) != address(pawn) || !qualified(scope, now) || !can_act(scope.seat))
            return result(lua, false, "native_guest_primary_fixture_scope_unavailable");
        discard_expired(now);
        const bool pending_press = press.seat.pawn.Get() == pawn && now < press.expires;
        if (count || (edge == "release" ? !pending_press : pending_press) || sequence == max_sequence)
            return result(lua, false, "native_guest_primary_fixture_input_busy");
        const bool toggle = scope.item == &crowbar;
        const auto& first = toggle ? scope.completed : scope.started;
        ValueFactory factory;
        if (!factory.bind(action, first.value->GetStruct().Get()))
            return result(lua, false, "native_guest_primary_fixture_value_unavailable");
        const FixtureMode fixture(FixtureDispatch::tap);
        const auto before = sequence;
        const bool on_release = scope.item->action_on_release &&
            !silverfish::native_guest_item::active_loki_barrel(pawn, scope.seat.held.Get());
        if (!toggle && edge != "release")
        {
            factory.dispatch(pawn, action, first, true);
            if (press.seat.pawn.Get() != pawn || !qualified(scope, Clock::now()))
                return result(lua, false, "native_guest_primary_fixture_start_unverified");
            if (on_release && (sequence != before || count != 0))
                return result(lua, false, "native_guest_primary_fixture_fired_before_release");
        }
        if (edge == "press") return result(lua, true, "stock_held");
        factory.dispatch(pawn, action, scope.completed, false);
        if (press.seat.pawn.Get() || sequence != before + 1 || count != 1)
            return result(lua, false, "native_guest_primary_fixture_release_unverified");
        result(lua, true, "stock_pressed");
        lua.set_integer(static_cast<std::int64_t>(sequence));
        lua.set_integer(toggle ? 1 : 2);
        return 4;
    }

    int probe_held(const Lua& lua, bool melee_edges)
    {
        if (!available() || !(melee_edges ? scoped_melee_edges() : scoped_held_fire()) ||
            !fixtures(false) || lua.get_stack_size() != 2 ||
            !lua.is_integer(1) || !lua.is_string(2))
            return result(lua, false, "native_guest_held_fire_fixture_unavailable");
        const auto pawn_address = lua.get_integer();
        const auto edge = lua.get_string();
        const auto now = Clock::now();
        auto* pawn = scope.seat.pawn.Get();
        auto* action = scope.action.Get();
        if (pawn_address != address(pawn) || (edge != "press" && edge != "release") ||
            !qualified(scope, now) || !can_act(scope.seat))
            return result(lua, false, "native_guest_held_fire_fixture_scope_unavailable");
        check_held(now);
        discard_held(now);
        const bool starts = edge == "press";
        if (starts && !melee_edges && !stock_held_fire_selected())
            return result(lua, false, "native_guest_held_fire_fixture_requires_automatic_mode");
        if (held_count || count || fixture_dispatch != FixtureDispatch::none ||
            (starts ? held.id != 0 || (press.seat.pawn.Get() && now < press.expires) :
                held.id == 0 || held.proof != HeldProof::fixture || press.stroke != held.id))
            return result(lua, false, "native_guest_held_fire_fixture_input_busy");
        ValueFactory factory;
        if (!factory.bind(action, scope.started.value->GetStruct().Get()))
            return result(lua, false, "native_guest_held_fire_fixture_value_unavailable");
        const FixtureMode fixture(FixtureDispatch::held);
        const auto before = held_sequence;
        const auto stroke = starts ? before + 1 : held.id;
        factory.dispatch(pawn, action, starts ? scope.started : scope.completed, starts);
        if (held_sequence != before + 1 || held_count != 1 ||
            (starts ? held.id != stroke || press.stroke != stroke : held.id != 0 || press.seat.pawn.Get()))
            return result(lua, false, "native_guest_held_fire_fixture_edge_unverified");
        result(lua, true, starts ? "stock_press" : "stock_release");
        lua.set_integer(static_cast<std::int64_t>(held_sequence));
        lua.set_integer(static_cast<std::int64_t>(stroke));
        return 4;
    }

    int equip_host_fixture(const Lua& lua)
    {
        if (!available() || !host_enabled() || !fixtures(true) || lua.get_stack_size() != 5 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) || !lua.is_string(4) || !lua.is_string(5))
            return result(lua, false, "stock_host_camera_fixture_unavailable");
        const auto pawn_address = lua.get_integer();
        const auto controller_address = lua.get_integer();
        const auto world_address = lua.get_integer();
        Scope next;
        next.seat.host = true;
        next.item = &camera;
        if (pawn_address <= 0 || controller_address <= 0 || world_address <= 0 ||
            !parse_guid(lua.get_string(), next.guid) || lua.get_string() != camera_quest)
            return result(lua, false, "stock_host_camera_fixture_identity_unqualified");
        if (const auto failure = bind(next, pawn_address, controller_address, world_address, true); !failure.empty())
            return result(lua, false, failure);
        if (!can_act(next.seat)) return result(lua, false, "stock_host_camera_fixture_pawn_unavailable");

        auto* pawn = next.seat.pawn.Get();
        auto* stock = next.seat.stock.Get();
        auto* klass = find<U::UClass>(camera_path);
        auto* selected = field<U::FIntProperty>(stock, STR("PlayerEquipIndex"));
        ItemRow schema;
        if (!klass || !selected || !schema.bind() || !schema.ammo) return result(lua, false, "stock_host_camera_inventory_unavailable");
        auto* backpack = schema.array(stock, STR("PlayerBackpack"));
        auto* loadout = schema.array(stock, STR("PlayerEquipment"));
        if (!backpack || !loadout) return result(lua, false, "stock_host_camera_inventory_unavailable");
        U::FScriptArrayHelper bag(backpack, backpack->ContainerPtrToValuePtr<void>(stock));
        U::FScriptArrayHelper slots(loadout, loadout->ContainerPtrToValuePtr<void>(stock));
        const auto bag_count = bag.Num();
        const auto slot_count = slots.Num();
        const auto previous = selected->GetPropertyValueInContainer(stock);
        if (bag_count < 0 || bag_count > 4096 || slot_count < 1 || slot_count > 4096)
            return result(lua, false, "stock_host_camera_inventory_unavailable");

        int source_index = -1, target_index = -1, empty_slot = -1;
        for (int i = 0; i < bag_count; ++i)
        {
            const auto* row = bag.GetRawPtr(i);
            if (schema.identity(row) != next.guid) continue;
            if (source_index >= 0 || schema.row_class(row) != klass)
                return result(lua, false, "stock_host_camera_guid_conflict");
            source_index = i;
        }
        for (int i = 0; i < slot_count; ++i)
        {
            const auto* row = slots.GetRawPtr(i);
            if (schema.identity(row) == next.guid)
            {
                if (source_index >= 0 || target_index >= 0 || schema.row_class(row) != klass)
                    return result(lua, false, "stock_host_camera_guid_conflict");
                target_index = i;
            }
            else if (empty_slot < 0 && i != previous && !schema.row_class(row) && schema.identity(row) == Guid{})
                empty_slot = i;
        }
        if (target_index < 0 && (source_index < 0 || empty_slot < 0))
            return result(lua, false, "stock_host_camera_owned_row_or_empty_slot_unavailable");
        auto* held = next.seat.held.Get();
        if (target_index >= 0 && target_index == previous && live(held) && matching_local_item(next))
            return result(lua, true, "stock_camera_equipped");
        if (live(held) && (previous < 0 || previous >= slot_count || target_index == previous ||
            schema.row_class(slots.GetRawPtr(previous)) != held->GetClassPrivate() ||
            object_field(held, STR("Owner")) != pawn || object_field(held, STR("Instigator")) != pawn))
            return result(lua, false, "stock_host_camera_previous_equipment_unqualified");
        const auto* item = source_index >= 0 ? bag.GetRawPtr(source_index) : slots.GetRawPtr(target_index);
        const auto loaded = schema.ammo->GetPropertyValueInContainer(item);
        if (loaded != -1 && loaded != 0) return result(lua, false, "stock_host_camera_item_unqualified");

        auto* can_equip = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Check_CanUseEquipment"));
        auto* allowed = field<U::FBoolProperty>(can_equip, STR("ReturnValue"));
        auto* equip = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem"));
        struct Parameters { std::int32_t index{}; bool prev{}; } parameters;
        auto* index = input<U::FIntProperty>(equip, STR("Index"), offsetof(Parameters, index));
        auto* prev = input<U::FBoolProperty>(equip, STR("Prev"), offsetof(Parameters, prev));
        if (!allowed || allowed != can_equip->GetReturnProperty() || allowed->GetOffset_Internal() != 0 ||
            can_equip->GetOuterPrivate() != pawn->GetClassPrivate() || can_equip->GetNumParms() != 1 ||
            can_equip->GetParmsSize() != sizeof(bool) || !index || !prev || equip->GetReturnProperty() ||
            equip->GetOuterPrivate() != pawn->GetClassPrivate() || equip->GetNumParms() != 2 ||
            equip->GetParmsSize() < offsetof(Parameters, prev) + 1 || equip->GetParmsSize() > sizeof(Parameters) ||
            equip->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
            return result(lua, false, "stock_host_camera_equip_schema_unavailable");
        bool eligible{};
        pawn->ProcessEvent(can_equip, &eligible);
        if (!eligible || !current_player(next.seat)) return result(lua, false, "stock_host_camera_equip_refused");

        if (source_index >= 0)
        {
            target_index = empty_slot;
            U::CastField<U::FStructProperty>(loadout->GetInner())->CopyCompleteValue(slots.GetRawPtr(target_index), item);
            bag.RemoveValues(source_index, 1);
        }
        index->SetPropertyValueInContainer(&parameters, target_index);
        prev->SetPropertyValueInContainer(&parameters, false);
        pawn->ProcessEvent(equip, &parameters);
        next.seat.held = object_field(pawn, STR("EquipedItem"));
        next.seat.mirrored = next.seat.held.Get() != nullptr;
        auto* actor_ammo = field<U::FIntProperty>(next.seat.held.Get(), STR("Ammo"));
        if (!current_player(next.seat) || selected->GetPropertyValueInContainer(stock) != target_index ||
            !matching_local_item(next) || slots.Num() != slot_count || bag.Num() != bag_count - (source_index >= 0 ? 1 : 0) ||
            !actor_ammo || actor_ammo->GetPropertyValueInContainer(next.seat.held.Get()) != loaded ||
            schema.ammo->GetPropertyValueInContainer(slots.GetRawPtr(target_index)) != loaded)
            return result(lua, false, "mutation_unverified_stock_host_camera_equip");
        return result(lua, true, "stock_camera_equipped");
    }

    using ShotCall = silverfish::native_loot_crate_input::ToolCall;
    thread_local bool observing_blowtorch{};

    constexpr auto stock_fire_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:FireWeapon");
    constexpr auto stock_impact_path =
        STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/Wep_Projectile_Master_BP.Wep_Projectile_Master_BP_C:CalcDmg");
    constexpr auto flight_window = std::chrono::seconds(3);
    constexpr std::size_t resident_shot_limit = 64;
    using silverfish::native_guest_item::resident_projectile_limit;
    // A three-second flight window can hold 135 pellets at the SG-71 A's stock fire rate.
    constexpr std::size_t resident_pending_projectile_limit = resident_shot_limit * 3;
    // Keep the regular pellet batch size while allowing a full long-path contact.
    constexpr std::size_t resident_pellet_batch_limit = 640;
    constexpr int single_projectile_ordinal = -1;
    constexpr double maximum_contact_health = 10'000'000.0;
    using ShotVector = silverfish::native_guest_item::ShotVector;

    struct NpcHealthOutcome
    {
        double before, after;
    };

    struct UnresolvedImpactTarget
    {
        U::FWeakObjectPtr actor;
        std::optional<U::FWeakObjectPtr> prop_body;
    };

    struct ResidentImpact
    {
        std::string actor;
        std::optional<UnresolvedImpactTarget> unresolved;
        ShotVector point, velocity;
        std::string bone;
        std::optional<NpcHealthOutcome> outcome;
    };

    struct DeferredImpact
    {
        std::uint64_t capture, shot;
        Guid guid;
        ResidentImpact impact;
        int ordinal;
        Clock::time_point expires;
    };

    struct StockShotProjectile
    {
        U::FWeakObjectPtr actor;
        std::optional<ResidentImpact> impact;
        std::string detonation;
        std::array<U::FWeakObjectPtr, silverfish::native_guest_primary_input::projectile_prop_limit> props{};
    };

    struct StockShot
    {
        U::FWeakObjectPtr receiver, projectile_class;
        U::UFunction* fire{};
        const U::FFrame* frame{};
        ShotCall call{};
        Guid guid{};
        int before{}, expected_births{}, births{}, depth{}, impact_count{};
        bool owned{true}, direct_contact{};
        Clock::time_point expires, projectile_expires;
        std::array<StockShotProjectile, resident_projectile_limit> projectiles{};
        std::array<int, resident_projectile_limit> impact_order{};
    };

    struct PendingImpact
    {
        U::FWeakObjectPtr projectile;
        Guid guid;
        std::uint64_t shot;
        Clock::time_point expires;
        int ordinal;
        bool direct_contact{}, detonated{};
        unsigned num_props{};
    };

    struct ProjectileProp
    {
        U::FWeakObjectPtr actor;
        Guid guid;
        std::uint64_t shot, report{};
        int ordinal;
        unsigned child, reference{};
        Clock::time_point next_check{};
    };

    struct LocalNpcContact
    {
        U::FWeakObjectPtr target;
        double before;
        bool checks_kill_credit;
    };

    struct StockImpactCall
    {
        const U::UObject* projectile;
        const U::UFunction* function;
        const U::FFrame* frame;
        ShotCall call;
        unsigned depth{};
        LocalNpcContact npc;
        std::uint64_t report{};
        bool has_bone{};
    };

    using WeaponRecordKind = silverfish::native_guest_primary_input::WeaponRecordKind;

    struct ShotRecord
    {
        std::uint64_t sequence;
        std::string body;
        WeaponRecordKind kind;
        int births{};
        std::uint64_t pellet_shot{};
        std::size_t pellet_offset{};
        bool frozen{};
    };

    struct FixtureImpactWitness
    {
        U::FWeakObjectPtr projectile;
        ShotVector intended_contact;
        std::uint64_t sequence;
        Clock::time_point expires;
        bool saw_impact{};
    };

    struct ResidentShotScope
    {
        LocalPlayer seat;
        U::FWeakObjectPtr save;
        std::string session, visit, map, scope;
        std::optional<StockShot> active;
        std::optional<StockImpactCall> contact;
        std::deque<PendingImpact> impacts;
        std::deque<DeferredImpact> awaiting_target;
        std::deque<ProjectileProp> props;
        std::deque<ShotRecord> records;
        std::optional<FixtureImpactWitness> fixture_impact;
        std::pair<std::uint64_t, std::string> fixture_flight;
        U::FWeakObjectPtr fixture_defeat_target;
        Clock::time_point fixture_defeat_expires{};
        U::FWeakObjectPtr fixture_deferred_target;
        Clock::time_point fixture_reference_ready{};
    };

    thread_local ResidentShotScope resident_shots;
    thread_local std::uint64_t resident_shot_sequence{};
    std::array resident_shot_hooks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID,
        Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};
    bool resident_shot_hooks_ready{};

    bool current_resident_shooter()
    {
        const auto& current = resident_shots;
        auto* world = static_cast<U::UWorld*>(current.seat.world.Get());
        auto* save = current.save.Get();
        return world && live(save) && silverfish::native_guest_join::ordinary_local_report_matches(
                world, current.session, current.visit, current.map, current.scope) && current_player(current.seat) &&
            object_field(current.seat.pawn.Get(), STR("Save")) == save &&
            object_field(current.seat.instance.Get(), STR("SaveSlot_Ref")) == save;
    }

    struct StockMagazineRow
    {
        Guid guid;
        U::FIntProperty* ammo;
        void* row;
    };

    std::optional<StockMagazineRow> stock_local_magazine(U::UObject* receiver)
    {
        auto* pawn = resident_shots.seat.pawn.Get();
        auto* save = resident_shots.save.Get();
        if (!live(receiver) || object_field(pawn, STR("EquipedItem")) != receiver ||
            static_cast<U::AActor*>(receiver)->GetWorld() != resident_shots.seat.world.Get() ||
            object_field(receiver, STR("Owner")) != pawn || object_field(receiver, STR("Instigator")) != pawn) return {};

        ItemRow schema;
        auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (!selected || !schema.bind() || !schema.ammo) return {};
        auto* rows = schema.array(save, STR("PlayerEquipment"));
        if (!rows) return {};
        U::FScriptArrayHelper equipment(rows, rows->ContainerPtrToValuePtr<void>(save));
        const auto index = selected->GetPropertyValueInContainer(save);
        if (index < 0 || index >= equipment.Num() || equipment.Num() > 4096) return {};
        auto* row = equipment.GetRawPtr(index);
        if (schema.row_class(row) != receiver->GetClassPrivate()) return {};
        const auto guid = schema.identity(row);
        if (guid == Guid{}) return {};
        return StockMagazineRow{guid, schema.ammo, row};
    }

    std::string shot_guid(const Guid& guid)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
    }

    void append_npc_outcome(std::string& body, bool has_bone, const NpcHealthOutcome& outcome)
    {
        const auto before = std::format("{:.8f}", outcome.before);
        if (before == "0.00000000") return;
        // Only replicated NPCs have a stable shared identity for live health
        // deltas. Keep the existing terminal receipt on placed targets.
        if (outcome.after > 0. && (body.find("|npc:") == body.npos || outcome.after < 1.e-8 ||
                                  outcome.before - outcome.after < 1.e-8)) return;
        if (!has_bone) body.append("|-");
        body.append(std::format("|{},{:.8f}", before, outcome.after));
    }

    std::uint64_t queue_resident_impact(std::uint64_t shot, const Guid& guid, const ResidentImpact& impact, int ordinal)
    {
        if (impact.actor.empty())
        {
            auto* target = impact.unresolved ? impact.unresolved->actor.Get() : nullptr;
            if (!target || resident_shots.awaiting_target.size() >= resident_pending_projectile_limit ||
                resident_shot_sequence == max_sequence) return 0;
            const auto now = Clock::now();
            if (target == resident_shots.fixture_deferred_target.Get() && now < resident_shots.fixture_reference_ready)
                resident_shots.fixture_reference_ready = now + std::chrono::milliseconds{250};
            resident_shots.awaiting_target.push_back({++resident_shot_sequence, shot, guid, impact, ordinal,
                now + flight_window});
            return resident_shot_sequence;
        }
        if (resident_shots.records.size() >= resident_shot_limit || resident_shot_sequence == max_sequence) return 0;
        const auto& p = impact.point;
        const auto& v = impact.velocity;
        const bool pellet = ordinal != single_projectile_ordinal;
        const auto prefix = pellet ? std::format("#{}|", ordinal) : std::string{};
        auto body = std::format("{}|{}|{}{}|{:.4f},{:.4f},{:.4f}|{:.4f},{:.4f},{:.4f}",
            shot, shot_guid(guid), prefix, impact.actor, p[0], p[1], p[2], v[0], v[1], v[2]);
        if (!impact.bone.empty()) body.append("|").append(impact.bone);
        if (impact.outcome) append_npc_outcome(body, !impact.bone.empty(), *impact.outcome);
        if (body.size() > silverfish::native_guest_item::resident_contact_body_limit) return 0;
        const auto pellet_offset = pellet ? body.find('#') : 0;
        resident_shots.records.push_back({++resident_shot_sequence, std::move(body), WeaponRecordKind::contact, 0,
            pellet ? shot : 0, pellet_offset});
        return resident_shot_sequence;
    }

    void resolve_deferred_impacts(U::UWorld* world, Clock::time_point now)
    {
        for (auto it = resident_shots.awaiting_target.begin(); it != resident_shots.awaiting_target.end();)
        {
            const auto& pending = *it->impact.unresolved;
            auto* target = U::Cast<U::AActor>(pending.actor.Get());
            if (now >= it->expires || !silverfish::campaign_npc::is_actor_in_visible_world(target, world))
            {
                it = resident_shots.awaiting_target.erase(it);
                continue;
            }
            if (target != resident_shots.fixture_deferred_target.Get() || now >= resident_shots.fixture_reference_ready)
            {
                namespace items = silverfish::native_guest_item;
                if (!pending.prop_body)
                    it->impact.actor = items::shared_contact_identity(target);
                else
                {
                    auto identity = items::projectile_world_identity(
                        world, target, pending.prop_body->Get(), resident_shots.seat.server.Get());
                    if (!identity)
                    {
                        it = resident_shots.awaiting_target.erase(it);
                        continue;
                    }
                    it->impact.actor = std::move(*identity);
                }
                // Allocate the report sequence when it enters the FIFO. The shot ID
                // still identifies the already-spent round and the exact pellet.
                if (!it->impact.actor.empty() && queue_resident_impact(it->shot, it->guid, it->impact, it->ordinal))
                {
                    it = resident_shots.awaiting_target.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }

    bool queue_resident_detonation(std::uint64_t shot, const Guid& guid, int ordinal, std::string_view payload)
    {
        if (resident_shots.records.size() >= resident_shot_limit || resident_shot_sequence == max_sequence) return false;
        resident_shots.records.push_back({++resident_shot_sequence,
            std::format("{}|{}|!blast|{}|{}", shot, shot_guid(guid),
                ordinal == single_projectile_ordinal ? 0 : ordinal, payload), WeaponRecordKind::contact});
        return true;
    }

    void record_projectile_prop(U::UObject* actor, const Guid& guid,
        std::uint64_t shot, int ordinal, unsigned child)
    {
        auto& props = resident_shots.props;
        if (props.size() >= resident_pending_projectile_limit ||
            std::ranges::any_of(props, [actor](const auto& prop) { return prop.actor.Get() == actor; })) return;
        props.push_back({actor, guid, shot, 0, ordinal == single_projectile_ordinal ? 0 : ordinal, child});
    }

    void update_projectile_props(U::UWorld* world, Clock::time_point now)
    {
        namespace motion = silverfish::native_stock_prop_motion;
        auto& current = resident_shots;
        if (current.props.empty()) return;
        std::vector<U::FWeakObjectPtr> retired;
        for (auto it = current.props.begin(); it != current.props.end();)
        {
            auto& prop = *it;
            auto* actor = U::Cast<U::AActor>(prop.actor.Get());
            if (!live(actor) || actor->GetWorld() != world)
            {
                it = current.props.erase(it);
                continue;
            }
            if (!prop.report && now >= prop.next_check && current.records.size() < resident_shot_limit &&
                resident_shot_sequence < max_sequence)
            {
                prop.next_check = now + std::chrono::milliseconds{50};
                const auto payload = silverfish::native_anomaly_fields::sample_projectile_prop(world, actor);
                if (!payload.empty())
                {
                    prop.report = ++resident_shot_sequence;
                    current.records.push_back({prop.report, std::format("{}|{}|!prop|{}|{}|{}",
                        prop.shot, shot_guid(prop.guid), prop.ordinal, prop.child, payload), WeaponRecordKind::contact});
                }
            }
            if (prop.reference && now >= prop.next_check)
            {
                prop.next_check = now + std::chrono::milliseconds{50};
                auto* replica = motion::resolve_guest_runtime_reference(world, current.seat.server.Get(), prop.reference);
                if (replica && replica->GetClassPrivate() == actor->GetClassPrivate())
                {
                    retired.emplace_back(prop.actor);
                    it = current.props.erase(it);
                    continue;
                }
            }
            ++it;
        }
        for (const auto& retained : retired)
        {
            auto* actor = U::Cast<U::AActor>(retained.Get());
            if (current_resident_shooter() && live(actor) && actor->GetWorld() == world) actor->K2_DestroyActor();
        }
    }

    void freeze_contact_batch(std::deque<ShotRecord>& records)
    {
        auto& first = records.front();
        if (!first.pellet_shot || first.frozen) return;
        first.frozen = true;
        std::size_t count = 1;
        while (count < records.size() && count < resident_projectile_limit)
        {
            const auto& next = records[count];
            if (next.pellet_shot != first.pellet_shot ||
                first.body.size() + 1 + next.body.size() - next.pellet_offset > resident_pellet_batch_limit) break;
            first.body.push_back(';');
            first.body.append(next.body, next.pellet_offset);
            ++count;
        }
        if (count > 1) records.erase(records.begin() + 1, records.begin() + count);
    }

    std::optional<ShotVector> read_stock_vector(U::FStructProperty* field, const void* value, const U::TCHAR* type)
    {
        if (!field || field->GetSize() != sizeof(ShotVector) || field->GetStruct().Get() != find<U::UScriptStruct>(type))
            return {};
        ShotVector vector{};
        std::memcpy(vector.data(), field->ContainerPtrToValuePtr<void>(value), sizeof(vector));
        return std::ranges::all_of(vector, [](double axis) {
            return std::isfinite(axis) && std::abs(axis) <= 2'000'000.0;
        }) ? std::optional{vector} : std::nullopt;
    }

    struct WeaponCueSource
    {
        U::FWeakObjectPtr pawn, last_weapon;
        std::string map;
        Clock::time_point last_capture{};
        bool last_dry{};
        Clock::time_point last_swing{}, last_cycle{};
        U::FWeakObjectPtr cycle_rig, cycle_clip;
    };
    thread_local WeaponCueSource weapon_cue_source;
    struct ShotPresentation
    {
        const Iteration* call{};
        U::FWeakObjectPtr weapon;
        std::string shot;
        bool recoil{};
    };
    thread_local ShotPresentation shot_presentation;
    std::uint64_t weapon_cue_serial{};
    constexpr auto weapon_sound_path = STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation");
    U::FWeakObjectPtr weapon_sound_function;
    U::CallbackId weapon_sound_hook = U::InvalidCallbackId;
    U::FWeakObjectPtr turret_sound_function;
    U::CallbackId turret_sound_hook = U::InvalidCallbackId;

#include "resident_ballistic_decal.inc"
    constexpr auto weapon_cycle_path = STR("/Script/Engine.SkeletalMeshComponent:PlayAnimation");
    U::FWeakObjectPtr weapon_cycle_function;
    U::CallbackId weapon_cycle_hook = U::InvalidCallbackId;

    void capture_swing_cue(Iteration& call, U::UObject* weapon, U::UFunction* function)
    {
        namespace reflect = silverfish::weather_reflection;
        static const U::FName swing{STR("SwingStart"), U::FNAME_Add};
        if (weapon_cue_source.map.empty() || !function || function->GetFName() != swing ||
            !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented() || !live(weapon) ||
            function->GetNumParms() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) ||
            function != find<U::UFunction>(STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Master_BP.MeleeWep_Master_BP_C:SwingStart")))
            return;
        const auto now = Clock::now();
        if (now - weapon_cue_source.last_swing <= std::chrono::milliseconds{4}) return;
        auto* pawn = weapon_cue_source.pawn.Get();
        if (!live(pawn) || object_field(pawn, STR("EquipedItem")) != weapon ||
            object_field(weapon, STR("User")) != pawn || object_field(weapon, STR("Player_Ref")) != pawn) return;
        auto* state = object_field(pawn, STR("PlayerState"));
        auto* id = field<U::FIntProperty>(state, STR("PlayerId"));
        auto* animator = object_field(weapon, STR("As Melee Wep Anim BP"));
        auto* rig = object_field(weapon, STR("Wep_Skeli"));
        if (!live(state) || !id || !live(rig) || !live(animator) || rig->GetOuterPrivate() != weapon ||
            object_field(rig, STR("AnimScriptInstance")) != animator ||
            object_field(animator, STR("Wep_Object")) != weapon || reflect::flag(animator, STR("IsMidSwing")) != true) return;
        const auto player = id->GetPropertyValueInContainer(state);
        auto* row = field<U::FStructProperty>(animator, STR("ActiveAttack"));
        auto* type = row ? row->GetStruct().Get() : nullptr;
        if (player < 0 || !type || type != find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/MeleeAttack_Struct.MeleeAttack_Struct")))
            return;
        auto* animation = field<U::FObjectProperty>(type, STR("Animation_2_C8CAEADF40C9F2C76A885BA8E5E9AA27"));
        auto* rate_field = field<U::FNumericProperty>(type, STR("SwingRate_17_17DEA9B2431C48BC143445BD3516142E"));
        if (!animation || !rate_field || !rate_field->IsFloatingPoint()) return;
        const auto* data = row->ContainerPtrToValuePtr<void>(animator);
        auto* clip = animation->GetObjectPropertyValue(animation->ContainerPtrToValuePtr<void>(data));
        auto* sequence = find<U::UClass>(STR("/Script/Engine.AnimSequence"));
        if (!live(clip) || !sequence || !clip->IsA(sequence)) return;
        constexpr std::wstring_view clips = STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Assets/MeleWep_Anim/");
        const auto path = clip->GetPathName();
        if (!path.starts_with(clips)) return;
        const auto name = std::wstring_view{path}.substr(clips.size());
        const std::string_view kind = name == STR("Melee_Slash_01.Melee_Slash_01") ? "slash" :
            name == STR("Melee_Slash_Combo01.Melee_Slash_Combo01") ? "backhand" :
            name == STR("Melee_Charged_Smash_01.Melee_Charged_Smash_01") ? "overhead" : "";
        if (kind.empty()) return;
        reflect::Call length_call{clip, STR("/Script/Engine.AnimationAsset:GetPlayLength"), 1, sizeof(float)};
        auto* result = length_call.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!result) return;
        length_call.invoke(clip);
        const double length = result->GetPropertyValueInContainer(length_call.data.data());
        const auto rate = rate_field->GetFloatingPointPropertyValue(rate_field->ContainerPtrToValuePtr<void>(data));
        if (!std::isfinite(length) || length <= 0. || !std::isfinite(rate) || rate < .1 || rate > 10.) return;
        double position{};
        if (auto* montage = object_field(animator, STR("ActiveMontage")); live(montage))
        {
            reflect::Call read{animator, STR("/Script/Engine.AnimInstance:Montage_GetPosition"), 2, sizeof(void*) + sizeof(float)};
            auto* out = read.param<U::FFloatProperty>(STR("ReturnValue"), sizeof(void*), sizeof(float), true);
            if (out && read.object(STR("Montage"), 0, STR("/Script/Engine.AnimMontage")))
            {
                read.copy_at(0, montage);
                read.invoke(animator);
                const auto current = out->GetPropertyValueInContainer(read.data.data());
                if (std::isfinite(current) && current >= 0. && current < length) position = current;
            }
        }
        const auto body = std::format("melee|{}|{}|{:.4f}|{:.4f}", player, kind,
            std::clamp((length - position) / rate, .25, 1.5), std::clamp(position / length, 0., .75));
        if (silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map, body))
            weapon_cue_source.last_swing = now;
    }

    std::optional<ShotVector> muzzle_pose(U::UObject* muzzle, const U::TCHAR* path, const U::TCHAR* type)
    {
        auto* function = find<U::UFunction>(path);
        auto* result = function ? field<U::FStructProperty>(function, STR("ReturnValue")) : nullptr;
        if (!result || result != function->GetReturnProperty() || result->GetOffset_Internal() != 0 ||
            !function->HasAnyFunctionFlags(U::FUNC_Native) || function->GetNumParms() != 1 ||
            function->GetParmsSize() != sizeof(ShotVector)) return {};
        ShotVector args{};
        muzzle->ProcessEvent(function, args.data());
        return read_stock_vector(result, args.data(), type);
    }

    std::optional<double> weapon_cue_value(U::UObject* weapon, const U::TCHAR* name, double low, double high)
    {
        auto* property = field<U::FNumericProperty>(weapon, name);
        if (!property || !property->IsFloatingPoint()) return {};
        const auto value = property->GetFloatingPointPropertyValue(property->ContainerPtrToValuePtr<void>(weapon));
        return std::isfinite(value) && value >= low && value <= high ? std::optional{value} : std::nullopt;
    }

    void capture_turret_cue(U::UFunction* function, const void* arguments)
    {
        namespace reflect = silverfish::weather_reflection;
        auto* pawn = U::Cast<U::AActor>(weapon_cue_source.pawn.Get());
        if (!arguments || !live(pawn) || !silverfish::native_host_resume::ordinary_active()) return;
        auto* muzzle_arg = input<U::FObjectProperty>(function, STR("AttachToComponent"), 8);
        auto* sound_arg = input<U::FObjectProperty>(function, STR("Sound"), 0);
        if (!muzzle_arg || !sound_arg) return;
        auto* muzzle = muzzle_arg->GetObjectPropertyValue(muzzle_arg->ContainerPtrToValuePtr<void>(arguments));
        if (!reflect::exact(muzzle, STR("/Script/Engine.ArrowComponent"))) return;
        auto* turret = U::Cast<U::AActor>(reflect::owner(muzzle));
        constexpr auto base_path = STR("/Game/Classes/NPCs/NPC_Assets/Turret_Master_BP.Turret_Master_BP_C");
        auto* base = reflect::find<U::UClass>(base_path);
        if (!base || !reflect::live_actor(turret, pawn->GetWorld()) || !turret->IsA(base) ||
            object_field(turret, STR("Arrow_Muzzle")) != muzzle || reflect::flag(turret, STR("Alive")) != true) return;
        auto* role = field<U::FByteProperty>(turret, STR("Role"));
        auto* sound = sound_arg->GetObjectPropertyValue(sound_arg->ContainerPtrToValuePtr<void>(arguments));
        if (!role || role->GetPropertyValueInContainer(turret) != 3 || !live(sound) ||
            object_field(turret, STR("FireSound")) != sound) return;
        const auto path = RC::to_utf8_string(turret->GetClassPrivate()->GetPathName());
        if (!silverfish::content_paths::item_class(std::string_view{path}, 160)) return;
        const auto point = muzzle_pose(muzzle, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), vector_struct);
        const auto rotation = muzzle_pose(muzzle, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), rotator_struct);
        const auto volume = weapon_cue_value(turret, STR("Fire_Volume"), 0, 10);
        if (!point || !rotation || !volume) return;
        // The stock FireRound gameplay and projectile remain on the host.
        silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map,
            std::format("{}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|1|{:.2f}|0",
                path, (*point)[0], (*point)[1], (*point)[2], std::remainder((*rotation)[0], 360.),
                std::remainder((*rotation)[1], 360.), std::remainder((*rotation)[2], 360.), *volume));
    }

    void capture_contact_sound(U::UFunction* function, const void* arguments)
    {
        auto* pawn = U::Cast<U::AActor>(weapon_cue_source.pawn.Get());
        if (!arguments || !live(pawn)) return;
        const auto get_object = [function, arguments](const U::TCHAR* name, int offset) {
            auto* property = input<U::FObjectProperty>(function, name, offset);
            return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(arguments)) : nullptr;
        };
        auto* source = U::Cast<U::AActor>(get_object(STR("WorldContextObject"), 0));
        if (!live(source) || source == pawn || source->GetWorld() != pawn->GetWorld()) return;
        auto* sound = get_object(STR("Sound"), 8);
        auto* attenuation = get_object(STR("AttenuationSettings"), 0x50);
        if (!live(sound)) return;

        std::string_view kind;
        if (!attenuation && source == object_field(pawn, STR("EquipedItem")) && object_field(source, STR("User")) == pawn)
        {
            auto* melee = find<U::UClass>(STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Master_BP.MeleeWep_Master_BP_C"));
            if (melee && source->IsA(melee)) kind = "melee-impact";
        }
        else if (silverfish::native_host_resume::ordinary_active() && object_field(source, STR("Melee_SFX")) == sound)
        {
            auto* npc = find<U::UClass>(STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C"));
            auto* role = field<U::FByteProperty>(source, STR("Role"));
            constexpr auto falloff = STR("/Game/Assets/Sounds/SoundClasses/Default_Attenuation.Default_Attenuation");
            if (npc && source->IsA(npc) && role && role->GetPropertyValueInContainer(source) == 3 &&
                attenuation && attenuation == find<U::UObject>(falloff)) kind = "npc-impact";
        }
        std::optional<int> thrower;
        if (!attenuation && kind.empty() && silverfish::native_host_resume::ordinary_active())
        {
            auto* family = find<U::UClass>(STR("/Game/Classes/Equipment/Grenade_Master_BP.Grenade_Master_BP_C"));
            if (family && source->IsA(family))
            {
                auto* user = U::Cast<U::AActor>(object_field(source, STR("Player_Ref")));
                auto* state = live(user) ? object_field(user, STR("PlayerState")) : nullptr;
                auto* player = field<U::FIntProperty>(state, STR("PlayerId"));
                auto* role = field<U::FByteProperty>(user, STR("Role"));
                if (player && role && role->GetPropertyValueInContainer(user) == 3 &&
                    user->GetWorld() == pawn->GetWorld() && object_field(user, STR("EquipedItem")) == source &&
                    object_field(source, STR("User")) == user &&
                    (sound == object_field(source, STR("Sound_Prime")) || sound == object_field(source, STR("Sound_Throw"))))
                {
                    const auto id = player->GetPropertyValueInContainer(state);
                    if (id >= 0) thrower = id;
                }
            }
        }
        if (kind.empty() && !thrower) return;
        const auto matches = [function, arguments](const U::TCHAR* name, int offset, float expected) {
            auto* property = input<U::FFloatProperty>(function, name, offset);
            return property && property->GetPropertyValueInContainer(arguments) == expected;
        };
        if (!matches(STR("VolumeMultiplier"), 0x40, 1.f) || !matches(STR("PitchMultiplier"), 0x44, 1.f) ||
            !matches(STR("StartTime"), 0x48, 0.f)) return;
        const auto path = RC::to_utf8_string(sound->GetPathName());
        if ((!thrower && !path.starts_with("/Game/Assets/Sounds/")) ||
            !silverfish::content_paths::asset(std::string_view{path}, 192)) return;
        const auto point = read_stock_vector(input<U::FStructProperty>(function, STR("Location"), 16), arguments,
            STR("/Script/CoreUObject.Vector"));
        if (!point) return;
        if (thrower) silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map,
            std::format("throw-sound|{}|{:.2f}|{:.2f}|{:.2f}|{}", path, (*point)[0], (*point)[1], (*point)[2], *thrower));
        else silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map,
            std::format("{}|{}|{:.2f}|{:.2f}|{:.2f}", kind, path, (*point)[0], (*point)[1], (*point)[2]));
    }

    void capture_weapon_cue(U::UObject* receiver, U::UFunction* function, const void* arguments, bool dry)
    {
        auto* pawn = U::Cast<U::AActor>(weapon_cue_source.pawn.Get());
        auto* equipped = live(pawn) ? object_field(pawn, STR("EquipedItem")) : nullptr;
        if (!live(equipped)) return;
        constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
        std::optional<ShotVector> click_point;
        if (dry)
        {
            constexpr auto click_path =
                STR("/Game/Assets/Sounds/CUEs/Weapon_Cues/Reload_Cues/TriggerClick_Cue.TriggerClick_Cue");
            if (!arguments) return;
            auto* sound = input<U::FObjectProperty>(function, STR("Sound"), 8);
            auto* click = find<U::UObject>(click_path);
            if (!sound || !click || sound->GetObjectPropertyValue(sound->ContainerPtrToValuePtr<void>(arguments)) != click)
                return;
            auto* context = input<U::FObjectProperty>(function, STR("WorldContextObject"), 0);
            if (!context) return;
            receiver = context->GetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(arguments));
            click_point = read_stock_vector(input<U::FStructProperty>(function, STR("Location"), 16), arguments, vector_type);
            if (!click_point) return;
        }
        else if (function != find<U::UFunction>(
            STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:SpawnProjectile"))) return;
        if (!live(receiver) || (receiver != equipped &&
            receiver != silverfish::native_guest_item::active_loki_barrel(pawn, equipped))) return;
        auto* weapon = U::Cast<U::AActor>(receiver);
        if (!weapon || weapon->GetWorld() != pawn->GetWorld()) return;
        const auto now = Clock::now();
        if (weapon_cue_source.last_weapon.Get() == weapon && weapon_cue_source.last_dry == dry &&
            now - weapon_cue_source.last_capture <= std::chrono::milliseconds{4}) return;
        std::string row;
        if (click_point)
        {
            row = std::format("dry|{:.2f}|{:.2f}|{:.2f}",
                (*click_point)[0], (*click_point)[1], (*click_point)[2]);
        }
        else
        {
            const auto path = RC::to_utf8_string(weapon->GetClassPrivate()->GetPathName());
            if (!silverfish::content_paths::item_class(std::string_view{path}, 160)) return;
            auto* muzzle = object_field(weapon, STR("Arrow_Muzzle"));
            auto* scene = find<U::UClass>(STR("/Script/Engine.SceneComponent"));
            if (!live(muzzle) || !scene || !muzzle->IsA(scene) || muzzle->GetOuterPrivate() != weapon) return;
            const auto point = muzzle_pose(muzzle, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), vector_type);
            const auto rotation = muzzle_pose(muzzle, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"),
                STR("/Script/CoreUObject.Rotator"));
            const auto scale = weapon_cue_value(weapon, STR("MuzzleFlash_Scale"), 0, 10);
            const auto volume = weapon_cue_value(weapon, STR("Fire_Volume"), 0, 10);
            const auto pitch = weapon_cue_value(weapon, STR("Fire_PitchShift"), -24, 24);
            if (!point || !rotation || !scale || !volume || !pitch) return;
            row = std::format("{}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}",
                path, (*point)[0], (*point)[1], (*point)[2],
                std::remainder((*rotation)[0], 360.0), std::remainder((*rotation)[1], 360.0),
                std::remainder((*rotation)[2], 360.0), *scale, *volume, *pitch - 2.0);
        }
        if (!dry && shot_presentation.call && shot_presentation.weapon.Get() == weapon && shot_presentation.shot.empty())
            shot_presentation.shot = std::move(row);
        else if (!silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map, row)) return;
        weapon_cue_source.last_weapon = weapon;
        weapon_cue_source.last_capture = now;
        weapon_cue_source.last_dry = dry;
    }

    void observe_shot_recoil(U::UObject* weapon, U::UFunction* function, const void* arguments)
    {
        if (!shot_presentation.call || shot_presentation.shot.empty() || shot_presentation.recoil ||
            weapon != shot_presentation.weapon.Get() || !arguments ||
            function != find<U::UFunction>(STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:ApplyRecoil")))
            return;
        auto* pawn = weapon_cue_source.pawn.Get();
        if (!live(pawn) || object_field(pawn, STR("EquipedItem")) != weapon) return;
        auto* state = object_field(pawn, STR("PlayerState"));
        auto* id = field<U::FIntProperty>(state, STR("PlayerId"));
        if (!live(state) || !id || id->GetPropertyValueInContainer(state) < 0) return;
        const auto location = read_stock_vector(input<U::FStructProperty>(function, STR("WepTranslation"), 0),
            arguments, vector_struct);
        const auto rotation = read_stock_vector(input<U::FStructProperty>(function, STR("WepRotation"), 0x18),
            arguments, rotator_struct);
        const auto recovery = weapon_cue_value(weapon, STR("Anim_Recoil_RecoveryTime"), .02, 1.5);
        if (!location || !rotation || !recovery) return;
        const auto delta = silverfish::stock_recoil::compose({0., 90., 0.}, *rotation);
        if (!delta || !silverfish::stock_recoil::valid(*location, *delta, *recovery)) return;
        shot_presentation.shot.append(std::format("|{}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.3f}",
            id->GetPropertyValueInContainer(state), (*location)[0], (*location)[1], (*location)[2],
            (*delta)[0], (*delta)[1], (*delta)[2], *recovery));
        shot_presentation.recoil = true;
    }

    void end_shot_presentation(Iteration& call)
    {
        if (shot_presentation.call != &call) return;
        if (!shot_presentation.shot.empty() && !call.OriginalFunctionCallPrevented())
            silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map, shot_presentation.shot);
        shot_presentation = {};
    }

    bool placed_enemy(U::UObject* target)
    {
        if (!live(target) || !target->HasAnyFlags(U::RF_WasLoaded)) return false;
        constexpr std::array roots{STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C"),
            STR("/Game/Classes/NPCs/NPC_Drones/NPC_Drone.NPC_Drone_C"),
            STR("/Game/Classes/NPCs/NPC_Assets/Turret_Master_BP.Turret_Master_BP_C")};
        for (const U::UStruct* type = target->GetClassPrivate(); type; type = type->GetSuperStruct())
        {
            const auto path = type->GetPathName();
            if (std::ranges::any_of(roots, [&](const auto* root) { return path == root; })) return true;
        }
        return false;
    }

    std::optional<ResidentImpact> read_resident_impact(U::UObject* projectile, U::UFunction* function,
        const void* arguments, std::optional<LocalNpcContact>& npc)
    {
        auto* pawn = resident_shots.seat.pawn.Get();
        if (!arguments || !live(projectile) || function != find<U::UFunction>(stock_impact_path) ||
            projectile->GetFunctionByNameInChain(function->GetFName()) != function ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || function->GetNumParms() != 1 ||
            function->GetReturnProperty() || object_field(projectile, STR("Owner")) != pawn ||
            object_field(projectile, STR("Instigator")) != pawn || !current_resident_shooter()) return {};

        auto* hit = input<U::FStructProperty>(function, STR("Hit"), 0);
        auto* type = hit ? hit->GetStruct().Get() : nullptr;
        if (!type || type != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            function->GetParmsSize() != hit->GetSize()) return {};
        const auto* data = hit->ContainerPtrToValuePtr<void>(arguments);
        auto* component_field = field<U::FWeakObjectProperty>(type, STR("Component"));
        auto* component = component_field ? component_field->GetPropertyValueInContainer(data).Get() : nullptr;
        auto* target = live(component) ? U::Cast<U::AActor>(component->GetOuterPrivate()) : nullptr;
        auto* world = static_cast<U::UWorld*>(resident_shots.seat.world.Get());
        if (!target || target == pawn || !silverfish::campaign_npc::is_actor_in_visible_world(target, world)) return {};
        namespace items = silverfish::native_guest_item;
        auto actor = silverfish::native_guest_melee::player_contact_identity(target);
        const bool player = !actor.empty();
        std::optional<UnresolvedImpactTarget> unresolved;
        std::string bone;
        auto world_identity = player ? std::nullopt
            : items::projectile_world_identity(world, target, component, resident_shots.seat.server.Get());
        const auto must_wait_for_reference = [target] {
            return std::ranges::any_of(resident_shots.awaiting_target,
                [target](const auto& entry) { return entry.impact.unresolved->actor.Get() == target; }) ||
                (resident_shots.fixture_deferred_target.Get() == target && Clock::now() < resident_shots.fixture_reference_ready);
        };
        if (world_identity)
        {
            if (world_identity->empty() || (world_identity->starts_with("runtime:") && must_wait_for_reference()))
                unresolved = UnresolvedImpactTarget{U::FWeakObjectPtr{target}, U::FWeakObjectPtr{component}};
            else
                actor = std::move(*world_identity);
        }
        else if (!player)
        {
            auto* alive = field<U::FBoolProperty>(target, STR("Alive"));
            const bool spawned = silverfish::campaign_npc::is_spawned_stock_npc(target);
            if (!alive || !alive->GetPropertyValueInContainer(target) ||
                (!placed_enemy(target) && !spawned)) return {};
            actor = items::shared_contact_identity(target);
            if (spawned && (actor.empty() || must_wait_for_reference()))
            {
                auto* role = field<U::FByteProperty>(target, STR("Role"));
                if (!role || role->GetPropertyValueInContainer(target) != 1) return {};
                actor.clear();
                unresolved = UnresolvedImpactTarget{U::FWeakObjectPtr{target}, {}};
            }
            if (items::resident_projectile_mesh(target) == component)
            {
                auto* bone_field = field<U::FNameProperty>(type, STR("BoneName"));
                const auto name = bone_field ? bone_field->GetPropertyValueInContainer(data) : U::FName{};
                if (!name.IsNone())
                {
                    auto token = RC::to_utf8_string(name.ToString());
                    if (items::valid_resident_projectile_bone(token)) bone = std::move(token);
                }
            }
        }
        const auto point = read_stock_vector(field<U::FStructProperty>(type, STR("ImpactPoint")), data,
            STR("/Script/Engine.Vector_NetQuantize"));
        const auto velocity = read_stock_vector(field<U::FStructProperty>(projectile, STR("Velocity")), projectile,
            STR("/Script/CoreUObject.Vector"));
        if ((actor.empty() && !unresolved) || !point || !velocity ||
            std::hypot((*velocity)[0], (*velocity)[1], (*velocity)[2]) < 1.0) return {};
        if (!player && !world_identity && !resident_shots.contact)
        {
            namespace npcs = silverfish::campaign_npc;
            auto* role = field<U::FByteProperty>(target, STR("Role"));
            auto* health = field<U::FDoubleProperty>(target, STR("Health"));
            const auto death = npcs::stock_npc_death(target);
            if (death.function && role && role->GetPropertyValueInContainer(target) == 1 && health)
            {
                if (resident_shots.fixture_defeat_target.Get() == target &&
                    Clock::now() < resident_shots.fixture_defeat_expires)
                {
                    resident_shots.fixture_defeat_target.Reset();
                    health->SetPropertyValueInContainer(target, 1.);
                }
                const auto before = health->GetPropertyValueInContainer(target);
                if (std::isfinite(before) && before > 0. && before <= maximum_contact_health)
                    npc = LocalNpcContact{target, before, death.kind == npcs::StockDeathKind::character};
            }
        }
        return ResidentImpact{std::move(actor), std::move(unresolved), *point, *velocity, std::move(bone), {}};
    }

    void log_fixture_impact(std::uint64_t sequence, U::UFunction* function, const void* arguments,
        const std::optional<ResidentImpact>& impact)
    {
        auto& witness = resident_shots.fixture_impact;
        if (!witness || witness->sequence != sequence || witness->saw_impact) return;
        witness->saw_impact = true;
        auto* hit = function == find<U::UFunction>(stock_impact_path) && arguments
            ? input<U::FStructProperty>(function, STR("Hit"), 0) : nullptr;
        auto* type = hit ? hit->GetStruct().Get() : nullptr;
        auto* component_field = type && type == find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) &&
            function->GetParmsSize() == hit->GetSize() ? field<U::FWeakObjectProperty>(type, STR("Component")) : nullptr;
        auto* component = component_field ? component_field->GetPropertyValueInContainer(
            hit->ContainerPtrToValuePtr<void>(arguments)).Get() : nullptr;
        auto* actor = live(component) ? U::Cast<U::AActor>(component->GetOuterPrivate()) : nullptr;
        const auto location = component_field ? read_stock_vector(field<U::FStructProperty>(type, STR("ImpactPoint")),
            hit->ContainerPtrToValuePtr<void>(arguments), STR("/Script/Engine.Vector_NetQuantize")).value_or(ShotVector{}) : ShotVector{};
        auto& [flight_sequence, flight] = resident_shots.fixture_flight;
        const bool reportable = impact.has_value();
        if (flight_sequence == sequence)
        {
            flight.append(std::format("|impact={}|component={}|point={:.2f},{:.2f},{:.2f}|reportable={}",
                live(actor) ? RC::to_utf8_string(actor->GetPathName()) : "-",
                live(component) ? RC::to_utf8_string(component->GetName()) : "-",
                location[0], location[1], location[2], reportable));
            if (impact && impact->unresolved)
                flight.append(impact->unresolved->prop_body
                    ? "|awaiting-prop-reference" : "|awaiting-npc-reference");
        }
        RC::Output::send<RC::LogLevel::Warning>(
            STR("[SilverfishCoopNative] Stock projectile fixture shot={} impact_actor={} component={} point=({},{},{}) reportable={}\n"),
            sequence, live(actor) ? actor->GetPathName() : STR("-"),
            live(component) ? component->GetName() : STR("-"), location[0], location[1], location[2], reportable);
    }

    void capture_resident_contact(Iteration& call, U::UObject* projectile, U::UFunction* function,
        const void* arguments, ShotCall source, const U::FFrame* frame)
    {
        auto& contact = resident_shots.contact;
        if (contact && contact->projectile == projectile)
        {
            if (contact->call == source && contact->frame == frame && contact->function == function) ++contact->depth;
            return;
        }
        if (call.OriginalFunctionCallPrevented()) return;

        std::optional<LocalNpcContact> npc;
        if (auto& shot = resident_shots.active; shot && shot->direct_contact)
        {
            const auto birth = std::ranges::find_if(shot->projectiles, [projectile](const auto& entry) {
                return entry.actor.Get() == projectile;
            });
            if (birth != shot->projectiles.end())
            {
                if (birth->impact) return;
                birth->impact = read_resident_impact(projectile, function, arguments, npc);
                log_fixture_impact(resident_shot_sequence + 1, function, arguments, birth->impact);
                if (birth->impact)
                    shot->impact_order[shot->impact_count++] = static_cast<int>(birth - shot->projectiles.begin());
                if (npc) contact = StockImpactCall{projectile, function, frame, source, 0, *npc};
                return;
            }
        }
        auto& impacts = resident_shots.impacts;
        const auto now = Clock::now();
        const auto shot = std::ranges::find_if(impacts, [projectile, now](const PendingImpact& candidate) {
            return candidate.direct_contact && candidate.expires > now && candidate.projectile.Get() == projectile;
        });
        if (shot == impacts.end()) return;
        const auto impact = read_resident_impact(projectile, function, arguments, npc);
        log_fixture_impact(shot->shot, function, arguments, impact);
        if (impact)
        {
            const auto report = queue_resident_impact(shot->shot, shot->guid, *impact, shot->ordinal);
            if (report && npc)
                contact = StockImpactCall{projectile, function, frame, source, 0, *npc, report, !impact->bone.empty()};
            shot->direct_contact = false;
        }
    }

    void finish_resident_contact(Iteration& call, U::UObject* projectile, U::UFunction* function,
        ShotCall source, const U::FFrame* frame)
    {
        auto& contact = resident_shots.contact;
        if (!contact || contact->projectile != projectile || contact->function != function ||
            contact->call != source || contact->frame != frame || !U::IsInGameThreadRaw()) return;
        if (contact->depth)
        {
            --contact->depth;
            return;
        }
        const auto sample = *contact;
        contact.reset();
        if (call.OriginalFunctionCallPrevented() || !current_resident_shooter()) return;

        auto* target = U::Cast<U::AActor>(sample.npc.target.Get());
        auto* world = static_cast<U::UWorld*>(resident_shots.seat.world.Get());
        if (!silverfish::campaign_npc::is_actor_in_visible_world(target, world) ||
            (sample.npc.checks_kill_credit && object_field(target, STR("LastDamagedMe")) != resident_shots.seat.pawn.Get())) return;
        auto* alive = field<U::FBoolProperty>(target, STR("Alive"));
        auto* health = field<U::FDoubleProperty>(target, STR("Health"));
        if (!alive || !health) return;
        const auto after = health->GetPropertyValueInContainer(target);
        if (!std::isfinite(after) || after < -maximum_contact_health) return;
        // The character damage graph writes Health and signals the death graph
        // separately. Exact last-attacker credit and a depleted Health prove
        // this hit even before the death graph clears Alive.
        const bool dead = sample.npc.checks_kill_credit ? after <= 0. : !alive->GetPropertyValueInContainer(target);
        if (!dead && (after <= 0. || after >= sample.npc.before)) return;

        // Stock machines can flip Alive without subtracting the lethal hit.
        const NpcHealthOutcome outcome{sample.npc.before, dead && after > 0. ? 0. : after};
        if (sample.report)
        {
            auto& records = resident_shots.records;
            const auto record = std::ranges::find(records, sample.report, &ShotRecord::sequence);
            if (record != records.end() && record->kind == WeaponRecordKind::contact && !record->frozen)
                append_npc_outcome(record->body, sample.has_bone, outcome);
            else
            {
                const auto deferred = std::ranges::find(resident_shots.awaiting_target, sample.report, &DeferredImpact::capture);
                if (deferred != resident_shots.awaiting_target.end()) deferred->impact.outcome = outcome;
            }
        }
        else if (auto& active = resident_shots.active; active)
        {
            const auto birth = std::ranges::find_if(active->projectiles, [projectile](const auto& entry) {
                return entry.actor.GetEvenIfUnreachable() == projectile;
            });
            if (birth != active->projectiles.end() && birth->impact) birth->impact->outcome = outcome;
        }
    }

    void resident_shot_pre(Iteration& call, U::UObject* receiver, U::UFunction* function, const void* arguments,
        ShotCall source, const U::FFrame* frame = nullptr)
    {
        if (!receiver || !function || (resident_shots.session.empty() && weapon_cue_source.map.empty()) ||
            !U::IsInGameThreadRaw()) return;
        static const U::FName fire_name{STR("FireWeapon")}, impact_name{STR("CalcDmg")};
        static const U::FName spawn_name{STR("SpawnProjectile")}, recoil_name{STR("ApplyRecoil")};
        const auto name = function->GetFName();
        if (const auto& witness = resident_shots.fixture_impact;
            witness && witness->projectile.Get() == receiver && name == U::FName{STR("StopBullet"), U::FNAME_Find} && arguments)
        {
            auto* hit = field<U::FBoolProperty>(function, STR("Hit"));
            if (hit && hit->HasAnyPropertyFlags(U::CPF_Parm))
                RC::Output::send<RC::LogLevel::Warning>(
                    STR("[SilverfishCoopNative] Stock projectile fixture stop shot={} hit={}\n"),
                    witness->sequence, hit->GetPropertyValueInContainer(arguments));
        }
        static const U::FName primary_name{STR("Use_Item_Primary")};
        if (!resident_shots.session.empty() && name == primary_name && !call.OriginalFunctionCallPrevented())
            observing_blowtorch = silverfish::native_loot_crate_input::begin_blowtorch_use(receiver, function, arguments, source, frame);
        if (name == recoil_name)
        {
            if (!call.OriginalFunctionCallPrevented()) observe_shot_recoil(receiver, function, arguments);
            return;
        }
        if (!weapon_cue_source.map.empty() && name == fire_name && !shot_presentation.call &&
            !call.OriginalFunctionCallPrevented() && function == find<U::UFunction>(stock_fire_path) &&
            live(weapon_cue_source.pawn.Get()) && object_field(weapon_cue_source.pawn.Get(), STR("EquipedItem")) == receiver)
            shot_presentation = {&call, receiver, {}, false};
        if (name == spawn_name)
        {
            if (!weapon_cue_source.map.empty() && !call.OriginalFunctionCallPrevented())
                capture_weapon_cue(receiver, function, arguments, false);
            return;
        }
        if (resident_shots.session.empty()) return;
        if (name == impact_name)
        {
            capture_resident_contact(call, receiver, function, arguments, source, frame);
            return;
        }
        if (name != fire_name) return;
        if (resident_shots.seat.pawn.Get() && object_field(resident_shots.seat.pawn.Get(), STR("EquipedItem")) == receiver)
            silverfish::native_guest_reload_input::observe_local_result();
        if (auto& active = resident_shots.active; active)
        {
            if (active->call == source && active->frame == frame && active->fire == function &&
                active->receiver.Get() == receiver) ++active->depth;
            return;
        }
        if (call.OriginalFunctionCallPrevented() || resident_shots.records.size() >= resident_shot_limit ||
            resident_shot_sequence == max_sequence ||
            object_field(resident_shots.seat.pawn.Get(), STR("EquipedItem")) != receiver || !current_resident_shooter() ||
            function != find<U::UFunction>(stock_fire_path) || receiver->GetFunctionByNameInChain(name) != function ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || function->GetNumParms() ||
            function->GetParmsSize() || function->GetReturnProperty()) return;

        const auto saved = stock_local_magazine(receiver);
        auto* ammo = field<U::FIntProperty>(receiver, STR("Ammo"));
        if (!saved || !ammo) return;
        const auto before = ammo->GetPropertyValueInContainer(receiver);
        if (before < 1 || before > 4096 || saved->ammo->GetPropertyValueInContainer(saved->row) != before) return;
        int expected_births{};
        bool direct_contact{};
        auto* projectile = silverfish::native_guest_item::stock_resident_projectile(
            receiver, expected_births, direct_contact);
        if (!projectile || expected_births < 1 || expected_births > resident_projectile_limit) return;

        StockShot active;
        active.call = source;
        active.frame = frame;
        active.fire = function;
        active.receiver = receiver;
        active.projectile_class = projectile;
        active.guid = saved->guid;
        active.before = before;
        active.expected_births = expected_births;
        active.direct_contact = direct_contact;
        const auto started = Clock::now();
        active.expires = started + flight_window;
        auto* defaults = projectile->GetClassDefaultObject().Get();
        auto* lifetime = field<U::FDoubleProperty>(defaults, STR("Life"));
        const auto seconds = lifetime ? lifetime->GetPropertyValueInContainer(defaults) : 0.;
        // The HE launcher can keep its projectile alive for twenty seconds.
        const auto authored = std::isfinite(seconds) ? std::clamp(seconds + .5, 3., 120.) : 3.;
        active.projectile_expires = started + std::chrono::milliseconds{static_cast<int>(authored * 1000)};
        resident_shots.active.emplace(std::move(active));
    }

    void resident_shot_birth(Iteration&, U::AActor* actor)
    {
        auto& active = resident_shots.active;
        if (!active || !actor || !U::IsInGameThreadRaw() || actor->GetClassPrivate() != active->projectile_class.Get() ||
            actor->GetWorld() != resident_shots.seat.world.Get()) return;
        auto* pawn = resident_shots.seat.pawn.Get();
        auto* owner = object_field(actor, STR("Owner"));
        auto* instigator = object_field(actor, STR("Instigator"));
        if (!pawn || (owner != pawn && instigator != pawn)) return;

        const auto ordinal = active->births++;
        if (ordinal >= active->expected_births) return;
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        active->owned = active->owned && owner == pawn && instigator == pawn && role &&
            role->GetPropertyValueInContainer(actor) == 3;
        active->projectiles[ordinal].actor = actor;
    }

    void resident_shot_post(Iteration& call, U::UObject* receiver, U::UFunction* function, ShotCall source,
        const U::FFrame* frame = nullptr)
    {
        namespace reload = silverfish::native_guest_reload_input;
        if (reload::local_result_pending() && function && receiver && U::IsInGameThreadRaw())
        {
            static const U::FName update_mag{STR("Update_Mag")};
            if (function->GetFName() == update_mag && !call.OriginalFunctionCallPrevented() &&
                object_field(resident_shots.seat.pawn.Get(), STR("EquipedItem")) == receiver)
                reload::observe_local_result();
        }
        if (observing_blowtorch)
            observing_blowtorch = silverfish::native_loot_crate_input::finish_blowtorch_use(receiver, function,
                call.OriginalFunctionCallPrevented(), source, frame);
        finish_resident_contact(call, receiver, function, source, frame);
        auto& active = resident_shots.active;
        if (!active || active->fire != function || active->call != source || active->frame != frame ||
            !U::IsInGameThreadRaw() || active->receiver.Get() != receiver) return;
        if (active->depth > 0)
        {
            --active->depth;
            return;
        }
        auto shot = std::move(*active);
        active.reset();
        if (call.OriginalFunctionCallPrevented() || shot.births != shot.expected_births || !shot.owned ||
            !current_resident_shooter() ||
            resident_shots.records.size() >= resident_shot_limit || resident_shot_sequence == max_sequence) return;

        const auto saved = stock_local_magazine(receiver);
        const auto after = shot.before - 1;
        auto* ammo = field<U::FIntProperty>(receiver, STR("Ammo"));
        if (!saved || saved->guid != shot.guid || !ammo || ammo->GetPropertyValueInContainer(receiver) != after) return;
        const auto stored = saved->ammo->GetPropertyValueInContainer(saved->row);
        if (stored != shot.before && stored != after) return;
        if (stored == shot.before)
        {
            // A stock weapon can debit the live actor before mirroring its inventory row.
            saved->ammo->SetPropertyValueInContainer(saved->row, after);
            if (saved->ammo->GetPropertyValueInContainer(saved->row) != after) return;
        }

        const auto serial = ++resident_shot_sequence;
        auto report = std::format("{}|{}|{}", shot_guid(shot.guid), shot.before, after);
        if (shot.direct_contact)
        {
            const int round = silverfish::native_guest_item::direct_round_id(
                U::Cast<U::UClass>(shot.projectile_class.Get()), shot.births);
            if (round) report.append(std::format("|{}", round));
        }
        resident_shots.records.push_back({serial, std::move(report), WeaponRecordKind::shot, shot.births});
        if (auto& witness = resident_shots.fixture_impact; witness && witness->sequence == serial)
        {
            witness->projectile = shot.projectiles.front().actor;
            auto* projectile = witness->projectile.Get();
            const auto velocity = live(projectile) ? read_stock_vector(field<U::FStructProperty>(projectile, STR("Velocity")),
                projectile, STR("/Script/CoreUObject.Vector")) : std::nullopt;
            const auto start = velocity ? static_cast<U::AActor*>(projectile)->K2_GetActorLocation() : U::FVector{};
            const auto& point = witness->intended_contact;
            const auto direction = velocity.value_or(ShotVector{});
            if (resident_shots.fixture_flight.first == serial)
                resident_shots.fixture_flight.second.append(
                    std::format("|start={:.2f},{:.2f},{:.2f}|velocity={:.2f},{:.2f},{:.2f}",
                        start.X(), start.Y(), start.Z(), direction[0], direction[1], direction[2]));
            RC::Output::send<RC::LogLevel::Warning>(
                STR("[SilverfishCoopNative] Stock projectile fixture shot={} start=({},{},{}) target=({},{},{}) velocity=({},{},{})\n"),
                serial, start.X(), start.Y(), start.Z(), point[0], point[1], point[2], direction[0], direction[1], direction[2]);
        }
        const bool single_projectile = shot.births == 1;
        for (int index = 0; index < shot.impact_count; ++index)
        {
            const auto ordinal = shot.impact_order[index];
            queue_resident_impact(serial, shot.guid, *shot.projectiles[ordinal].impact,
                single_projectile ? single_projectile_ordinal : ordinal);
        }
        auto& pending = resident_shots.impacts;
        for (int ordinal = 0; ordinal < shot.births; ++ordinal)
        {
            const auto& birth = shot.projectiles[ordinal];
            const auto reported_ordinal = single_projectile ? single_projectile_ordinal : ordinal;
            const bool detonated = !birth.detonation.empty();
            if (detonated) queue_resident_detonation(serial, shot.guid, reported_ordinal, birth.detonation);
            const bool direct = shot.direct_contact && !birth.impact;
            unsigned child{};
            for (const auto& prop : birth.props)
                if (auto* actor = prop.Get()) record_projectile_prop(actor, shot.guid, serial, reported_ordinal, child++);
            if (!birth.actor.Get()) continue;
            if (pending.size() == resident_pending_projectile_limit) pending.pop_front();
            pending.push_back({birth.actor, shot.guid, serial, shot.projectile_expires, reported_ordinal, direct, detonated, child});
        }
    }

    void install_resident_shot_hooks()
    {
        if (resident_shot_hooks_ready || !env("SILVERFISH_COOP_RESIDENT_TITLE") || !env("SILVERFISH_COOP_NATIVE_ZONE"))
            return;
        install_resident_decal_hook();
        if (auto* method = silverfish::weather_reflection::find<U::UFunction>(
                STR("/Script/Engine.GameplayStatics:SpawnSoundAttached"));
            method && method->HasAnyFunctionFlags(U::FUNC_Native) && method->HasAnyFunctionFlags(U::FUNC_Static) &&
            method->GetNumParms() == 14 && method->GetParmsSize() == 0x78 && turret_sound_hook == U::InvalidCallbackId)
        {
            turret_sound_hook = method->RegisterPreHook(
                [method](U::UnrealScriptFunctionCallableContext& call, void*) {
                    if (!U::IsInGameThreadRaw() || weapon_cue_source.map.empty() ||
                        (call.TheStack.Node() != method && call.TheStack.CurrentNativeFunction() != method)) return;
                    capture_turret_cue(method, call.TheStack.Locals());
                }, nullptr);
            if (turret_sound_hook != U::InvalidCallbackId) turret_sound_function = method;
        }
        if (auto* sound = find<U::UFunction>(weapon_sound_path); sound && sound->HasAnyFunctionFlags(U::FUNC_Native))
        {
            weapon_sound_hook = sound->RegisterPreHook(
                [sound](U::UnrealScriptFunctionCallableContext& call, void*) {
                    if (!U::IsInGameThreadRaw() || weapon_cue_source.map.empty() ||
                        (call.TheStack.Node() != sound && call.TheStack.CurrentNativeFunction() != sound)) return;
                    capture_weapon_cue(call.Context, sound, call.TheStack.Locals(), true);
                    capture_contact_sound(sound, call.TheStack.Locals());
                }, nullptr);
            if (weapon_sound_hook != U::InvalidCallbackId) weapon_sound_function = sound;
        }
        constexpr auto skinned_type = STR("/Script/Engine.SkeletalMeshComponent");
        auto* animation = find<U::UFunction>(weapon_cycle_path);
        if (animation && animation->GetOuterPrivate() == find<U::UClass>(skinned_type) &&
            animation->HasAnyFunctionFlags(U::FUNC_Native) && animation->GetNumParms() == 2 &&
            animation->GetParmsSize() == sizeof(void*) + 1 && !animation->GetReturnProperty())
        {
            auto* looping = input<U::FBoolProperty>(animation, STR("bLooping"), sizeof(void*));
            auto* clip = input<U::FObjectProperty>(animation, STR("NewAnimToPlay"), 0);
            if (looping && clip && clip->GetPropertyClass().Get() == find<U::UClass>(STR("/Script/Engine.AnimationAsset")))
            {
                weapon_cycle_hook = animation->RegisterPreHook(
                    [animation, clip, looping](U::UnrealScriptFunctionCallableContext& call, void*) {
                        if (!U::IsInGameThreadRaw() || weapon_cue_source.map.empty() ||
                            (call.TheStack.Node() != animation && call.TheStack.CurrentNativeFunction() != animation))
                            return;
                        const auto* params = call.TheStack.Locals();
                        if (params && !looping->GetPropertyValueInContainer(params))
                            silverfish::native_guest_primary_input::observe_weapon_cycle(call.Context,
                                clip->GetObjectPropertyValue(clip->ContainerPtrToValuePtr<void>(params)));
                    }, nullptr);
                if (weapon_cycle_hook != U::InvalidCallbackId) weapon_cycle_function = animation;
            }
        }
        resident_shot_hooks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* receiver, U::UFunction* function, void* arguments) {
                resident_shot_pre(call, receiver, function, arguments, ShotCall::event);
            }, {false, false, owner, STR("Observe stock resident firearm calls")});
        resident_shot_hooks[1] = Hook::RegisterProcessEventPostCallback(
            [](Iteration& call, U::UObject* receiver, U::UFunction* function, void*) {
                resident_shot_post(call, receiver, function, ShotCall::event);
                end_shot_presentation(call);
                capture_swing_cue(call, receiver, function);
                if (!weapon_cue_source.map.empty() && !call.OriginalFunctionCallPrevented())
                    silverfish::resident_avatar_equipment::observe_consumable_use(
                        receiver, function, weapon_cue_source.pawn.Get(), weapon_cue_source.map);
            }, {false, false, owner, STR("Read completed resident firearm calls")});
        const auto script_pre = [](Iteration& call, U::UObject* receiver, U::FFrame& frame, ShotCall source) {
            if ((!resident_shots.session.empty() || !weapon_cue_source.map.empty()) && frame.Object() == receiver)
                resident_shot_pre(call, receiver, frame.Node(), frame.Locals(), source, &frame);
        };
        const auto script_post = [](Iteration& call, U::UObject* receiver, U::FFrame& frame, ShotCall source) {
            if (resident_shots.active || resident_shots.contact || observing_blowtorch ||
                silverfish::native_guest_reload_input::local_result_pending())
                resident_shot_post(call, receiver, frame.Node(), source, &frame);
            end_shot_presentation(call);
            capture_swing_cue(call, receiver, frame.Node());
            if (!weapon_cue_source.map.empty() && frame.Object() == receiver && !call.OriginalFunctionCallPrevented())
                silverfish::resident_avatar_equipment::observe_consumable_use(
                    receiver, frame.Node(), weapon_cue_source.pawn.Get(), weapon_cue_source.map);
        };
        resident_shot_hooks[2] = Hook::RegisterProcessInternalPreCallback(
            [script_pre](Iteration& call, U::UObject* receiver, U::FFrame& frame, void*) {
                script_pre(call, receiver, frame, ShotCall::internal);
            }, {false, false, owner, STR("Observe reflected resident firearm calls")});
        resident_shot_hooks[3] = Hook::RegisterProcessInternalPostCallback(
            [script_post](Iteration& call, U::UObject* receiver, U::FFrame& frame, void*) {
                script_post(call, receiver, frame, ShotCall::internal);
            }, {false, false, owner, STR("Read reflected resident firearm results")});
        resident_shot_hooks[4] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [script_pre](Iteration& call, U::UObject* receiver, U::FFrame& frame, void*) {
                script_pre(call, receiver, frame, ShotCall::script);
            }, {false, false, owner, STR("Observe stock Blueprint firing and impact")});
        resident_shot_hooks[5] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            [script_post](Iteration& call, U::UObject* receiver, U::FFrame& frame, void*) {
                script_post(call, receiver, frame, ShotCall::script);
            }, {false, false, owner, STR("Verify Blueprint firing spent one round")});
        resident_shot_hooks[6] = Hook::RegisterBeginPlayPreCallback(
            resident_shot_birth, {false, false, owner, STR("Identify the exact resident shot projectile")});
        resident_shot_hooks_ready = std::ranges::all_of(resident_shot_hooks, [](auto id) { return id != Hook::ERROR_ID; });
    }

    void uninstall_resident_shot_hooks()
    {
        uninstall_resident_decal_hook();
        if (auto* method = static_cast<U::UFunction*>(turret_sound_function.Get());
            method && turret_sound_hook != U::InvalidCallbackId) method->UnregisterHook(turret_sound_hook);
        turret_sound_hook = U::InvalidCallbackId;
        turret_sound_function.Reset();
        if (auto* sound = static_cast<U::UFunction*>(weapon_sound_function.Get());
            sound && weapon_sound_hook != U::InvalidCallbackId) sound->UnregisterHook(weapon_sound_hook);
        weapon_sound_hook = U::InvalidCallbackId;
        weapon_sound_function.Reset();
        if (auto* animation = static_cast<U::UFunction*>(weapon_cycle_function.Get());
            animation && weapon_cycle_hook != U::InvalidCallbackId) animation->UnregisterHook(weapon_cycle_hook);
        weapon_cycle_hook = U::InvalidCallbackId;
        weapon_cycle_function.Reset();
        weapon_cue_source = {};
        shot_presentation = {};
        resident_shot_hooks_ready = false;
        for (auto& id : resident_shot_hooks)
        {
            if (id != Hook::ERROR_ID) Hook::UnregisterCallback(id);
            id = Hook::ERROR_ID;
        }
    }
}

namespace silverfish::native_guest_primary_input
{
    bool publish_resident_weapon_cue(std::string_view map, std::string_view cue)
    {
        constexpr std::uint64_t limit = 999'999'999'999'999;
        return U::IsInGameThreadRaw() && weapon_cue_serial < limit &&
            silverfish::local_bridge::publish_weapon_cue(map, std::format("{}|{}", ++weapon_cue_serial, cue));
    }

    bool play_resident_decal(U::UWorld* world, std::string_view material_path, std::string_view surface_path,
        const ShotVector& point, const ShotVector& rotation, const ShotVector& size)
    {
        namespace reflect = silverfish::weather_reflection;
        if (!U::IsInGameThreadRaw() || !live(world) || !stock_decal_material(material_path) ||
            !authored_decal_surface(surface_path) || !decal_pose(point, rotation, size)) return false;
        const auto surface_name = RC::to_wstring(surface_path);
        auto* surface = find_decal_surface(world, surface_path);
        if (!qualified_decal_surface(surface, world) || surface->GetPathName() != surface_name) return false;
        const U::FWeakObjectPtr surface_ref{surface}, world_ref{world};
        const auto material_name = RC::to_wstring(material_path);
        auto* material = reflect::find(material_name.c_str());
        if (!material) material = U::FSoftObjectPath{U::FString{material_name.c_str()}}.TryLoad();
        auto* material_class = reflect::find<U::UClass>(material_interface);
        if (!live(material) || !material_class || !material->IsA(material_class) ||
            material->GetPathName() != material_name || world_ref.Get() != world || surface_ref.Get() != surface ||
            !qualified_decal_surface(surface, world)) return false;

        constexpr auto settings_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* remember = reflect::find<U::UFunction>(
            STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:RegisterDecal"));
        if (!reflect::exact(instance, settings_class) || !remember || remember->GetOuterPrivate() != instance->GetClassPrivate() ||
            remember->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native | U::FUNC_Static) || remember->GetNumParms() != 1 ||
            remember->GetParmsSize() != sizeof(void*) || remember->GetReturnProperty()) return false;
        auto* decal_arg = input<U::FObjectProperty>(remember, STR("Decal"), 0);
        if (!decal_arg || decal_arg->GetPropertyClass().Get() != reflect::find<U::UClass>(decal_component_type)) return false;

        auto* library = reflect::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflect::Call spawn{library, spawn_decal_path, 9, 0x70, true};
        if (!spawn.object(STR("DecalMaterial"), 0, material_interface) ||
            !spawn.structure(STR("DecalSize"), 8, sizeof(ShotVector), vector_struct) ||
            !spawn.object(STR("AttachToComponent"), 0x20, STR("/Script/Engine.SceneComponent")) ||
            !spawn.param<U::FNameProperty>(STR("AttachPointName"), 0x28, sizeof(U::FName)) ||
            !spawn.structure(STR("Location"), 0x30, sizeof(ShotVector), vector_struct) ||
            !spawn.structure(STR("Rotation"), 0x48, sizeof(ShotVector), rotator_struct) ||
            !spawn.param<U::FByteProperty>(STR("LocationType"), 0x60, 1) ||
            !spawn.param<U::FFloatProperty>(STR("LifeSpan"), 0x64, sizeof(float)) ||
            !spawn.object(STR("ReturnValue"), 0x68, decal_component_type, true)) return false;
        spawn.copy_at(0, material);
        spawn.copy_at(8, size);
        spawn.copy_at(0x20, surface);
        spawn.copy_at(0x28, U::FName{});
        spawn.copy_at(0x30, point);
        spawn.copy_at(0x48, rotation);
        spawn.copy_at(0x60, std::uint8_t{1});
        struct CaptureFence
        {
            bool before = std::exchange(playing_resident_decal, true);
            ~CaptureFence() { playing_resident_decal = before; }
        } fence;
        spawn.invoke(library);
        auto* decal = spawn.output(0x68);
        if (!reflect::exact(decal, decal_component_type)) return false;
        reflect::set_float(decal, STR("/Script/Engine.DecalComponent:SetFadeScreenSize"), STR("NewFadeScreenSize"), .002);
        // Keep the stock decal registry and its normal maximum for this world.
        instance->ProcessEvent(remember, &decal);
        return object_field(decal, STR("AttachParent")) == surface;
    }

    void observe_weapon_cycle(U::UObject* rig, U::UObject* animation)
    {
        if (!U::IsInGameThreadRaw() || weapon_cue_source.map.empty() || !live(rig) || !live(animation)) return;
        auto* pawn = U::Cast<U::AActor>(weapon_cue_source.pawn.Get());
        auto* weapon = U::Cast<U::AActor>(rig->GetOuterPrivate());
        auto* weapon_type = find<U::UClass>(STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C"));
        auto* sequence = find<U::UClass>(STR("/Script/Engine.AnimSequence"));
        if (!live(pawn) || !live(weapon) || !weapon_type || !weapon->IsA(weapon_type) ||
            weapon->GetWorld() != pawn->GetWorld() || object_field(pawn, STR("EquipedItem")) != weapon ||
            object_field(weapon, STR("Wep_Skeli")) != rig || object_field(weapon, STR("User")) != pawn ||
            object_field(weapon, STR("Player_Ref")) != pawn || !sequence || !animation->IsA(sequence) ||
            (object_field(weapon, STR("Reload_Wet_Anim")) != animation &&
                object_field(weapon, STR("Reload_Dry_Anim")) != animation && object_field(weapon, STR("Anim_Primary")) != animation))
            return;
        const auto now = Clock::now();
        if (weapon_cue_source.cycle_rig.Get() == rig && weapon_cue_source.cycle_clip.Get() == animation &&
            now - weapon_cue_source.last_cycle <= std::chrono::milliseconds{5}) return;
        auto* state = object_field(pawn, STR("PlayerState"));
        auto* id = field<U::FIntProperty>(state, STR("PlayerId"));
        if (!live(state) || !id) return;
        const auto player = id->GetPropertyValueInContainer(state);
        auto weapon_path = RC::to_utf8_string(weapon->GetClassPrivate()->GetPathName());
        auto clip_path = RC::to_utf8_string(animation->GetPathName());
        if (player < 0 || !silverfish::content_paths::item_class(std::string_view{weapon_path}, 160) ||
            !silverfish::content_paths::asset(std::string_view{clip_path}, 192)) return;
        if (publish_resident_weapon_cue(weapon_cue_source.map, std::format("cycle|{}|{}|{}", player, weapon_path, clip_path)))
        {
            weapon_cue_source.last_cycle = now;
            weapon_cue_source.cycle_rig = rig;
            weapon_cue_source.cycle_clip = animation;
        }
    }

    void observe_weapon_cues(U::AActor* pawn, std::string_view map)
    {
        if (weapon_cue_source.pawn.Get() == pawn && weapon_cue_source.map == map) return;
        shot_presentation = {};
        weapon_cue_source = {pawn, {}, std::string{map}};
    }

    bool matches_stock_spade_started(U::UObject* pawn, U::UFunction* function, const void* arguments)
    {
        static const U::FName name{STR("InpActEvt_IA_Use_Primary_K2Node_EnhancedInputActionEvent_36")};
        if (!U::IsInGameThreadRaw() || !function || function->GetFName() != name || !arguments ||
            !live(pawn) || pawn->GetClassPrivate() != find<U::UClass>(pawn_path)) return false;
        auto* action = find<U::UObject>(action_path);
        auto* type = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        if (!live(action) || !type || action->GetClassPrivate() != type) return false;
        const auto wrapper = bind_wrapper(pawn->GetClassPrivate(), action, started_path, 2);
        return function == wrapper.function.Get() && verifies_source(wrapper, action, arguments);
    }

    bool dispatch_crossroads_spade_fixture(RC::Unreal::UObject* pawn, RC::Unreal::UObject* spade, bool down)
    {
        if (!U::IsInGameThreadRaw() || !env("SILVERFISH_COOP_NATIVE_GUEST_SAVE") ||
            !env("SILVERFISH_COOP_NATIVE_ZONE") || !env("SILVERFISH_COOP_HEADLESS") ||
            !live(pawn) || !live(spade) || pawn->GetClassPrivate() != find<U::UClass>(pawn_path) ||
            !silverfish::native_host_dig::stock_spade_class(spade->GetClassPrivate()) ||
            object_field(pawn, STR("EquipedItem")) != spade) return false;
        auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
        auto* role = field<U::FByteProperty>(pawn, STR("Role"));
        if (!live(world) || world->GetPathName() != STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P") ||
            !role) return false;
        const auto local_role = role->GetPropertyValueInContainer(pawn);
        if (!(local_role == 3 && env("SILVERFISH_COOP_NATIVE_FIXTURES"))
#ifdef SILVERFISH_PRIVATE_STOCK_DIG
            && !(local_role == 2 && env("SILVERFISH_COOP_NATIVE_STOCK_DIG_PROOF"))
#endif
            ) return false;
        auto* action = find<U::UObject>(action_path);
        auto* type = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        if (!live(action) || !type || action->GetClassPrivate() != type) return false;
        const auto wrapper = bind_wrapper(pawn->GetClassPrivate(), action, down ? started_path : completed_path, down ? 2 : 16);
        ValueFactory factory;
        if (!wrapper.function.Get() || !factory.bind(action, wrapper.value->GetStruct().Get())) return false;
        factory.dispatch(pawn, action, wrapper, down);
        return true;
    }

    bool can_queue_local_reload(U::UObject* pawn, U::UObject* save)
    {
        return U::IsInGameThreadRaw() && resident_shot_hooks_ready && pawn && save &&
            resident_shots.seat.pawn.Get() == pawn && resident_shots.save.Get() == save &&
            resident_shots.records.size() < resident_shot_limit && resident_shot_sequence < max_sequence &&
            current_resident_shooter();
    }

    std::uint64_t queue_local_reload(U::UObject* pawn, U::UObject* save, std::string& body)
    {
        if (body.empty() || !can_queue_local_reload(pawn, save)) return 0;
        const auto serial = ++resident_shot_sequence;
        resident_shots.records.push_back({serial, std::move(body), WeaponRecordKind::reload});
        return serial;
    }

    std::optional<ResidentShot> observe_resident_shot(const session_observation::Snapshot& snapshot, U::UObject* save)
    {
        if (!U::IsInGameThreadRaw() || !resident_shot_hooks_ready) return {};
        const auto visit = native_guest_join::ordinary_visit(snapshot);
        if (!visit || visit->save != save || !native_guest_item::inventory_bootstrap_ready(save))
        {
            retire_resident_shots();
            return {};
        }
        auto& current = resident_shots;
        auto* pawn = snapshot.pawns.front().actor;
        if (current.seat.world.Get() != snapshot.world || current.seat.controller.Get() != snapshot.controller ||
            current.seat.driver.Get() != snapshot.driver || current.seat.server.Get() != snapshot.server_connection ||
            current.seat.pawn.Get() != pawn || current.save.Get() != save || current.session != visit->session ||
            current.visit != visit->visit || current.map != visit->map || current.scope != visit->scope)
        {
            current = {};
            current.seat.world = snapshot.world;
            current.seat.controller = snapshot.controller;
            current.seat.pawn = pawn;
            current.seat.local = object_field(snapshot.controller, STR("Player"));
            current.seat.instance = object_field(snapshot.world, STR("OwningGameInstance"));
            current.seat.driver = snapshot.driver;
            current.seat.server = snapshot.server_connection;
            current.save = save;
            current.session = visit->session;
            current.visit = visit->visit;
            current.map = visit->map;
            current.scope = visit->scope;
        }

        // Geometry is already queued if a stock impact never reaches its matching post callback.
        current.contact.reset();
        const auto now = Clock::now();
        if (!current.awaiting_target.empty()) resolve_deferred_impacts(snapshot.world, now);
        update_projectile_props(snapshot.world, now);
        if (auto& witness = current.fixture_impact; witness && (witness->saw_impact || now >= witness->expires))
        {
            if (!witness->saw_impact)
            {
                if (current.fixture_flight.first == witness->sequence)
                    current.fixture_flight.second.append(std::format("|no-contact|projectile-live={}",
                        live(witness->projectile.Get())));
                RC::Output::send<RC::LogLevel::Warning>(
                    STR("[SilverfishCoopNative] Stock projectile fixture shot={} no CalcDmg callback projectile_live={}\n"),
                    witness->sequence, live(witness->projectile.Get()));
            }
            witness.reset();
        }
        if (current.active && current.active->expires <= now) current.active.reset();
        std::erase_if(current.impacts, [now](const PendingImpact& shot) {
            return now >= shot.expires || !shot.projectile.Get();
        });
        if (current.records.empty()) return {};
        freeze_contact_batch(current.records);
        const auto& first = current.records.front();
        return ResidentShot{first.sequence, first.body, first.kind};
    }

    void consume_resident_shot(std::uint64_t sequence)
    {
        if (U::IsInGameThreadRaw() && !resident_shots.records.empty() &&
            resident_shots.records.front().sequence == sequence) resident_shots.records.pop_front();
    }

    void observe_projectile_detonation(U::AActor* projectile, std::string_view payload)
    {
        if (!projectile || payload.empty() || !U::IsInGameThreadRaw() || !current_resident_shooter() ||
            projectile->GetWorld() != resident_shots.seat.world.Get() ||
            object_field(projectile, STR("Instigator")) != resident_shots.seat.pawn.Get()) return;

        if (auto& active = resident_shots.active; active)
        {
            const auto recorded = std::ranges::find_if(active->projectiles, [projectile](const auto& birth) {
                return birth.actor.Get() == projectile;
            });
            if (recorded != active->projectiles.end())
            {
                if (recorded->detonation.empty()) recorded->detonation = payload;
                return;
            }
        }

        auto& pending = resident_shots.impacts;
        const auto now = Clock::now();
        const auto recorded = std::ranges::find_if(pending, [=](const auto& entry) {
            return !entry.detonated && entry.expires > now && entry.projectile.Get() == projectile;
        });
        if (recorded == pending.end() ||
            !queue_resident_detonation(recorded->shot, recorded->guid, recorded->ordinal, payload)) return;
        if (auto& witness = resident_shots.fixture_impact; witness && witness->sequence == recorded->shot)
            witness->saw_impact = true;
        recorded->detonated = true;
    }

    void observe_projectile_prop(U::AActor* projectile, U::AActor* actor)
    {
        if (!projectile || !actor || !U::IsInGameThreadRaw() || !current_resident_shooter() ||
            actor->GetWorld() != resident_shots.seat.world.Get() ||
            object_field(projectile, STR("Instigator")) != resident_shots.seat.pawn.Get()) return;
        if (auto& active = resident_shots.active; active)
        {
            const auto birth = std::ranges::find_if(active->projectiles, [projectile](const auto& entry) {
                return entry.actor.Get() == projectile;
            });
            if (birth != active->projectiles.end())
            {
                if (std::ranges::none_of(birth->props, [actor](const auto& prop) { return prop.Get() == actor; }))
                    if (const auto slot = std::ranges::find_if(birth->props, [](const auto& prop) { return !prop.Get(); });
                        slot != birth->props.end()) *slot = actor;
                return;
            }
        }
        const auto now = Clock::now();
        const auto recorded = std::ranges::find_if(resident_shots.impacts, [=](const auto& entry) {
            return entry.expires > now && entry.projectile.Get() == projectile;
        });
        if (recorded != resident_shots.impacts.end() && recorded->num_props < projectile_prop_limit)
            record_projectile_prop(actor, recorded->guid, recorded->shot, recorded->ordinal, recorded->num_props++);
    }

    bool acknowledge_projectile_prop(U::UWorld* world, std::string_view session, std::string_view visit,
        std::uint64_t sequence, unsigned reference)
    {
        auto& current = resident_shots;
        if (!U::IsInGameThreadRaw() || !sequence || !reference || reference > 65535 ||
            current.seat.world.Get() != world || current.session != session || current.visit != visit ||
            !native_guest_join::ordinary_visit_matches(world, session, visit, current.map, current.scope) ||
            !current_resident_shooter()) return false;
        const auto found = std::ranges::find(current.props, sequence, &ProjectileProp::report);
        if (found == current.props.end()) return true;
        if (found->reference && found->reference != reference) return false;
        found->reference = reference;
        return true;
    }

    void retire_resident_shots()
    {
        if (U::IsInGameThreadRaw() && !resident_shots.session.empty()) resident_shots = {};
    }

    bool arm_spawned_defeat_fixture(U::AActor* target, bool defer_reference)
    {
        if (!U::IsInGameThreadRaw() || !env("SILVERFISH_COOP_HEADLESS") ||
            (!env("SILVERFISH_COOP_NATIVE_STOCK_SPAWNED_NPC_SHOT_PROOF") && !env("SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF") &&
             !env("SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF")) ||
            !current_resident_shooter() || !silverfish::campaign_npc::is_spawned_stock_npc(target) ||
            !silverfish::campaign_npc::is_actor_in_visible_world(
                target, static_cast<U::UWorld*>(resident_shots.seat.world.Get())) ||
            !native_guest_item::shared_contact_identity(target).starts_with("npc:")) return false;
        resident_shots.fixture_defeat_target = target;
        resident_shots.fixture_defeat_expires = Clock::now() + flight_window;
        if (defer_reference)
        {
            resident_shots.fixture_deferred_target = target;
            resident_shots.fixture_reference_ready = resident_shots.fixture_defeat_expires;
        }
        return true;
    }

    std::string read_projectile_fixture_flight(std::uint64_t sequence)
    {
        if (!U::IsInGameThreadRaw() || !env("SILVERFISH_COOP_HEADLESS") || !current_resident_shooter() ||
            !sequence || resident_shots.fixture_flight.first != sequence) return {};
        return resident_shots.fixture_flight.second;
    }

    ResidentShotFixture press_ordinary_fixture(U::UObject* pawn, U::UObject* save, std::string_view guid,
                                               U::AActor* target, bool aim_through_release)
    {
        const bool jammer_proof = env("SILVERFISH_COOP_NATIVE_STOCK_JAMMER_PROOF");
        const bool named_proof = env("SILVERFISH_COOP_NATIVE_STOCK_FIRE_PROOF") ||
            env("SILVERFISH_COOP_NATIVE_STOCK_DOCK_SHOTGUN_PROOF") || jammer_proof;
        if (!env("SILVERFISH_COOP_HEADLESS") || !env("SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES") || !named_proof)
            return {false, "native_resident_shot_fixture_disabled"};
        if (!U::IsInGameThreadRaw() || !resident_shot_hooks_ready || !pawn || !save ||
            resident_shots.seat.pawn.Get() != pawn || resident_shots.save.Get() != save || !current_resident_shooter())
            return {false, "native_resident_shot_fixture_scope_unavailable"};
        if (resident_shots.active || resident_shots.records.size() >= resident_shot_limit ||
            resident_shot_sequence >= max_sequence - 1 || !can_act(resident_shots.seat))
            return {false, "native_resident_shot_fixture_input_busy"};

        auto* receiver = object_field(pawn, STR("EquipedItem"));
        const auto magazine = stock_local_magazine(receiver);
        auto* ammo = field<U::FIntProperty>(receiver, STR("Ammo"));
        const auto before = ammo ? ammo->GetPropertyValueInContainer(receiver) : -1;
        Guid expected{};
        int expected_births{};
        bool direct_contact{};
        if (!parse_guid(guid, expected) || !magazine || magazine->guid != expected || before < 1 ||
            magazine->ammo->GetPropertyValueInContainer(magazine->row) != before)
            return {false, "native_resident_shot_fixture_loaded_item_required", before};
        auto* projectile_type = native_guest_item::stock_resident_projectile(receiver, expected_births, direct_contact);
        if (!projectile_type) return {false, "native_resident_shot_fixture_loaded_item_required", before};
        const auto projectile_name = projectile_type->GetFName();
        const bool aim_for_detonation = !target && env("SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF") &&
            (projectile_name == U::FName{STR("Projectile_40mmGrenade_01_C")} ||
             projectile_name == U::FName{STR("Projectile_40mm_Thermo_C")} ||
             projectile_name == U::FName{STR("Projectile_40mm_Flare_C")} ||
             projectile_name == U::FName{STR("Projectile_40mm_Gas_C")});

        auto* action = find<U::UObject>(action_path);
        auto* action_type = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        if (!live(action) || !action_type || action->GetClassPrivate() != action_type)
            return {false, "native_resident_shot_fixture_action_unavailable", before};
        const auto started = bind_wrapper(pawn->GetClassPrivate(), action, started_path, 2);
        const auto completed = bind_wrapper(pawn->GetClassPrivate(), action, completed_path, 16);
        ValueFactory factory;
        if (!started.function.Get() || !completed.function.Get() ||
            started.value->GetStruct().Get() != completed.value->GetStruct().Get() ||
            !factory.bind(action, started.value->GetStruct().Get()))
            return {false, "native_resident_shot_fixture_wrapper_unavailable", before};

        namespace camera_pose = silverfish::native_guest_melee;
        struct FixtureComponentPose
        {
            U::FWeakObjectPtr component;
            camera_pose::StockCameraPose previous;
            bool changed{};

            bool restore()
            {
                if (!changed) return true;
                changed = !camera_pose::restore_stock_camera_pose(component.Get(), previous);
                return !changed;
            }

            ~FixtureComponentPose() { restore(); }
        };
        auto* camera = object_field(pawn, STR("Camera"));
        auto* camera_class = find<U::UClass>(STR("/Script/Engine.CameraComponent"));
        auto* controller = resident_shots.seat.controller.Get();
        auto* sight = field<U::FDoubleProperty>(pawn, STR("SightRange"));
        const double range = sight ? sight->GetPropertyValueInContainer(pawn) : 0.0;
        if (!live(camera) || !camera_class || !camera->IsA(camera_class) || camera->GetOuterPrivate() != pawn ||
            !std::isfinite(range) || range < 100.0)
            return {false, "native_resident_shot_fixture_camera_unavailable", before};

        auto* shooter = static_cast<U::AActor*>(pawn);
        struct FixturePosition
        {
            U::FWeakObjectPtr pawn;
            U::FWeakObjectPtr world;
            U::FVector position;
            U::FRotator rotation;
            bool moved{};

            bool restore()
            {
                if (!moved) return true;
                auto* actor = static_cast<U::AActor*>(pawn.Get());
                if (!live(actor) || actor->GetWorld() != world.Get()) return false;
                // Restore the pre-test pose without collision adjustment or the UE4SS float rotator wrapper.
                if (!native_actor_pose::set_location_rotation(actor, {position.X(), position.Y(), position.Z()},
                        {rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()}) ||
                    pawn.Get() != actor || actor->GetWorld() != world.Get()) return false;
                const auto actual = actor->K2_GetActorLocation();
                const auto facing = actor->K2_GetActorRotation();
                if (std::hypot(actual.X() - position.X(), actual.Y() - position.Y(), actual.Z() - position.Z()) > 0.5 ||
                    std::abs(std::remainder(facing.GetPitch() - rotation.GetPitch(), 360.0)) > 0.02 ||
                    std::abs(std::remainder(facing.GetYaw() - rotation.GetYaw(), 360.0)) > 0.02 ||
                    std::abs(std::remainder(facing.GetRoll() - rotation.GetRoll(), 360.0)) > 0.02) return false;
                moved = false;
                return true;
            }

            ~FixturePosition() { restore(); }
        };
        auto* world = shooter->GetWorld();
        FixturePosition position{shooter, world, shooter->K2_GetActorLocation(), shooter->K2_GetActorRotation()};
        FixtureComponentPose aim{U::FWeakObjectPtr(camera)}, muzzle_aim{};
        struct FixtureLane { ShotVector muzzle, contact; };
        std::optional<FixtureLane> lane;
        bool clear = false;
        if (target)
        {
            auto* alive = field<U::FBoolProperty>(target, STR("Alive"));
            const auto actor = native_guest_item::shared_contact_identity(target);
            const bool marked = (env("SILVERFISH_COOP_NATIVE_STOCK_SPAWNED_NPC_SHOT_PROOF") ||
                env("SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF") || env("SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF")) &&
                actor.starts_with("npc:") && silverfish::campaign_npc::is_spawned_stock_npc(target);
            const bool prop = env("SILVERFISH_COOP_NATIVE_STOCK_FIRE_PROOF") &&
                silverfish::native_stock_prop_motion::projectile_body(world, target, false);
            const bool environment = prop || (jammer_proof && native_guest_item::is_authored_destructible_contact(target, world));
            const bool active_npc = (placed_enemy(target) || marked) && alive && alive->GetPropertyValueInContainer(target);
            if ((!environment && !active_npc) || actor.empty() ||
                !silverfish::campaign_npc::is_actor_in_visible_world(target, world))
                return {false, "native_resident_shot_fixture_target_unavailable", before};
            const auto center = target->K2_GetActorLocation();
            if (!std::isfinite(center.X()) || !std::isfinite(center.Y()) || !std::isfinite(center.Z()))
                return {false, "native_resident_shot_fixture_target_unavailable", before};
            const auto try_local = [&] {
                const auto view = native_guest_item::capture_shot_view(pawn, receiver);
                if (!view.eye || !current_resident_shooter()) return false;
                const auto& eye = *view.eye;
                const double dx = center.X() - eye[0], dy = center.Y() - eye[1];
                const double distance = std::hypot(dx, dy);
                if (distance < (environment ? 100.0 : 175.0) || distance > 440.0) return false;
                constexpr double degrees = 180.0 / std::numbers::pi;
                const std::array heights{20.0, 45.0, -20.0, 0.0, 70.0, -45.0};
                for (const double height : std::span{heights}.first(environment ? heights.size() : 3))
                {
                    const double dz = center.Z() + height - eye[2];
                    const camera_pose::StockCameraPose candidate{
                        {std::atan2(dz, distance) * degrees, std::atan2(dy, dx) * degrees, 0.0}, {}};
                    if (!camera_pose::apply_stock_camera_pose(camera, controller, candidate, aim.previous)) return false;
                    aim.changed = true;
                    const auto aimed = native_guest_item::capture_shot_view(pawn, receiver);
                    if (aimed.muzzle && aimed.contact && aimed.contact_actor == actor)
                    {
                        lane = FixtureLane{*aimed.muzzle, *aimed.contact};
                        return true;
                    }
                    if (!aim.restore()) return false;
                }
                return false;
            };
            clear = try_local();
            constexpr std::array<std::array<double, 2>, 8> directions{{
                {1., 0.}, {0., 1.}, {-1., 0.}, {0., -1.},
                {0.707, 0.707}, {-0.707, 0.707}, {-0.707, -0.707}, {0.707, -0.707},
            }};
            const auto try_ring = [&](double distance, double elevation) {
                for (const auto& offset : directions)
                {
                    const U::FVector candidate{center.X() + distance * offset[0],
                        center.Y() + distance * offset[1], center.Z() + elevation};
                    if (!shooter->K2_TeleportTo(candidate, position.rotation)) continue;
                    position.moved = true;
                    if (try_local()) return true;
                }
                return false;
            };
            clear = clear || try_ring(260.0, 10.0) || try_ring(340.0, 10.0);
            // Environment targets can be small or sit on raised terrain.
            if (!clear && environment)
                clear = try_ring(150.0, 50.0) || try_ring(260.0, 135.0) || try_ring(340.0, 180.0);
            if (!clear) return {false, "native_resident_shot_fixture_target_lane_unavailable", before};
        }
        else if (aim_for_detonation)
        {
            const auto facing = position.rotation.GetYaw();
            constexpr std::array offsets{0., 90., 180., 270.};
            for (const auto offset : offsets)
            {
                const camera_pose::StockCameraPose ground{{-6.0, facing + offset, 0.0}, {}};
                if (!camera_pose::apply_stock_camera_pose(camera, controller, ground, aim.previous))
                    return {false, "native_resident_shot_fixture_camera_unavailable", before};
                aim.changed = true;
                const auto view = native_guest_item::capture_shot_view(pawn, receiver);
                if (view.muzzle && view.target && view.eye)
                {
                    const auto& from = *view.eye;
                    const auto& to = *view.target;
                    const auto distance = std::hypot(to[0] - from[0], to[1] - from[1], to[2] - from[2]);
                    if (distance >= 1000 && distance < range - 100)
                    {
                        lane = FixtureLane{*view.muzzle, to};
                        break;
                    }
                }
                if (!aim.restore()) return {false, "native_resident_shot_fixture_camera_restore", before};
            }
            if (!lane) return {false, "native_resident_shot_fixture_ground_impact_unavailable", before};
        }
        else
        {
            const auto try_sky = [&]() -> std::string_view {
                if (!current_resident_shooter()) return "native_resident_shot_fixture_scope_changed";
                constexpr std::array sightlines{ShotVector{89.0, 0.0, 0.0}, ShotVector{75.0, 0.0, 0.0},
                    ShotVector{75.0, 90.0, 0.0}, ShotVector{75.0, 180.0, 0.0}, ShotVector{75.0, 270.0, 0.0}};
                for (const auto& angles : sightlines)
                {
                    const camera_pose::StockCameraPose sky{angles, {}};
                    if (!camera_pose::apply_stock_camera_pose(camera, controller, sky, aim.previous))
                        return "native_resident_shot_fixture_camera_unavailable";
                    aim.changed = true;
                    const auto view = native_guest_item::capture_shot_view(pawn, receiver);
                    if (view.eye && view.target && view.muzzle && !view.contact && view.direction[2] > 0.9)
                    {
                        const auto& from = *view.eye;
                        const auto& to = *view.target;
                        const auto& direction = view.direction;
                        // The stock visibility trace reached its full endpoint.
                        clear = std::hypot(to[0] - from[0] - range * direction[0],
                            to[1] - from[1] - range * direction[1], to[2] - from[2] - range * direction[2]) < 1.0;
                    }
                    if (clear) return {};
                    if (!aim.restore()) return "native_resident_shot_fixture_camera_restore";
                }
                return {};
            };
            if (const auto error = try_sky(); !error.empty()) return {false, error, before};
            if (!clear)
            {
                // Earlier grouped actions may have left the guest under a roof.
                constexpr auto campfire = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
                    "PersistentLevel.CampFire_02_BP_C_1");
                auto* anchor = find<U::AActor>(campfire);
                if (live(anchor) && anchor->GetWorld() == world && anchor->GetPathName() == campfire &&
                    anchor->HasAnyFlags(U::RF_WasLoaded) &&
                    silverfish::campaign_npc::is_actor_in_visible_world(anchor, world))
                {
                    const auto point = anchor->K2_GetActorLocation();
                    constexpr std::array offsets{std::array{220.0, 0.0}, std::array{-220.0, 0.0},
                        std::array{0.0, 220.0}, std::array{0.0, -220.0}};
                    for (const auto& offset : offsets)
                    {
                        const U::FVector candidate{point.X() + offset[0], point.Y() + offset[1], point.Z() + 120.0};
                        if (!shooter->K2_TeleportTo(candidate, position.rotation)) continue;
                        position.moved = true;
                        if (const auto error = try_sky(); !error.empty()) return {false, error, before};
                        if (clear) break;
                    }
                }
            }
            if (!clear) return {false, "native_resident_shot_fixture_clear_sky_required", before};
        }

        struct FixtureSpread
        {
            U::FWeakObjectPtr receiver;
            std::array<U::FDoubleProperty*, 2> properties{};
            std::array<double, 2> previous{};
            bool applied{};

            bool zero(U::UObject* weapon)
            {
                auto* type = find<U::UClass>(STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"));
                auto* base = find<U::UClass>(STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C"));
                if (!type || !base || !live(weapon) || weapon->GetClassPrivate() != type || !type->IsChildOf(base))
                    return false;
                constexpr std::array names{STR("Variance_Horz"), STR("Variance_Vert")};
                for (std::size_t index = 0; index < names.size(); ++index)
                {
                    auto* property = field<U::FDoubleProperty>(base, names[index]);
                    if (!property || property != field<U::FDoubleProperty>(weapon, names[index]) ||
                        property->GetSize() != sizeof(double)) return false;
                    properties[index] = property;
                    previous[index] = property->GetPropertyValueInContainer(weapon);
                    if (!std::isfinite(previous[index])) return false;
                }
                receiver = weapon;
                applied = true;
                for (auto* property : properties) property->SetPropertyValueInContainer(weapon, 0.0);
                return std::ranges::all_of(properties, [weapon](auto* property) {
                    return property->GetPropertyValueInContainer(weapon) == 0.0;
                });
            }

            bool restore()
            {
                if (!applied) return true;
                auto* weapon = receiver.Get();
                if (!live(weapon)) return false;
                bool verified = true;
                for (std::size_t index = 0; index < properties.size(); ++index)
                {
                    properties[index]->SetPropertyValueInContainer(weapon, previous[index]);
                    verified &= properties[index]->GetPropertyValueInContainer(weapon) == previous[index];
                }
                applied = !verified;
                return verified;
            }

            ~FixtureSpread() { restore(); }
        } spread;

        const U::FWeakObjectPtr shot_receiver(receiver);
        const auto previous_sequence = resident_shot_sequence;
        if (lane)
        {
            if (object_field(pawn, STR("EquipedItem")) != receiver || !current_resident_shooter() ||
                (!aim_for_detonation && expected_births == 1 && !spread.zero(receiver)))
                return {false, "native_resident_shot_fixture_stock_variance_unavailable", before};
            auto* muzzle = object_field(receiver, STR("Arrow_Muzzle"));
            auto* arrow_class = find<U::UClass>(STR("/Script/Engine.ArrowComponent"));
            if (!live(muzzle) || !arrow_class || muzzle->GetClassPrivate() != arrow_class ||
                muzzle->GetOuterPrivate() != receiver) return {false, "native_resident_shot_fixture_stock_muzzle_unavailable", before};

            // The stock projectile launches along the actual muzzle. Camera tracing alone
            // cannot rotate the attached weapon between this fixture's synchronous calls.
            const auto& origin = lane->muzzle;
            const auto& contact = lane->contact;
            const double dx = contact[0] - origin[0], dy = contact[1] - origin[1], dz = contact[2] - origin[2];
            const auto distance = std::hypot(dx, dy, dz);
            if (!std::isfinite(distance) || distance < 25.0)
                return {false, "native_resident_shot_fixture_stock_muzzle_direction", before};
            constexpr double degrees = 180.0 / std::numbers::pi;
            const camera_pose::StockCameraPose desired{
                {std::atan2(dz, std::hypot(dx, dy)) * degrees, std::atan2(dy, dx) * degrees, 0.0}, {}};
            muzzle_aim.component = muzzle;
            muzzle_aim.changed = camera_pose::apply_stock_camera_pose(muzzle, controller, desired, muzzle_aim.previous);
            if (!muzzle_aim.changed) return {false, "native_resident_shot_fixture_stock_muzzle_direction", before};
            auto* forward = find<U::UFunction>(STR("/Script/Engine.SceneComponent:GetForwardVector"));
            auto* result = field<U::FStructProperty>(forward, STR("ReturnValue"));
            if (!result || result != forward->GetReturnProperty() || result->GetOffset_Internal() != 0 ||
                forward->GetOuterPrivate() != find<U::UClass>(STR("/Script/Engine.SceneComponent")) ||
                !forward->HasAnyFunctionFlags(U::FUNC_Native) || forward->GetNumParms() != 1 ||
                forward->GetParmsSize() != sizeof(ShotVector))
                return {false, "native_resident_shot_fixture_stock_muzzle_readback", before};
            ShotVector args{};
            muzzle->ProcessEvent(forward, args.data());
            const auto actual = read_stock_vector(result, args.data(), STR("/Script/CoreUObject.Vector"));
            if (!actual || ((*actual)[0] * dx + (*actual)[1] * dy + (*actual)[2] * dz) / distance < 0.99999)
                return {false, "native_resident_shot_fixture_stock_muzzle_readback", before};
            resident_shots.fixture_impact = FixtureImpactWitness{
                {}, contact, previous_sequence + 1, Clock::now() + flight_window};
            resident_shots.fixture_flight = {previous_sequence + 1,
                std::format("target={:.2f},{:.2f},{:.2f}", contact[0], contact[1], contact[2])};
        }
        const auto release = [&] {
            if (resident_shots.seat.pawn.Get() == pawn && current_resident_shooter())
                factory.dispatch(pawn, action, completed, false);
        };
        factory.dispatch(pawn, action, started, true);
        if (aim_through_release) release();
        const bool spread_restored = spread.restore();
        const bool muzzle_restored = muzzle_aim.restore() && [&] {
            if (!lane) return true;
            auto* muzzle = muzzle_aim.component.Get();
            const auto rotation = live(muzzle) ? read_stock_vector(field<U::FStructProperty>(muzzle, STR("RelativeRotation")),
                muzzle, STR("/Script/CoreUObject.Rotator")) : std::nullopt;
            return rotation && std::ranges::equal(*rotation, muzzle_aim.previous.rotation, [](double actual, double before) {
                return std::abs(std::remainder(actual - before, 360.0)) < 0.01;
            });
        }();
        if (!aim_through_release) release();
        const bool camera_restored = aim.restore();
        const bool position_restored = position.restore();
        if (!spread_restored) return {false, "native_resident_shot_fixture_stock_variance_restore_failed", before};
        if (!muzzle_restored) return {false, "native_resident_shot_fixture_stock_muzzle_restore_failed", before};
        if (!camera_restored) return {false, "native_resident_shot_fixture_camera_restore_failed", before};
        if (!position_restored) return {false, "native_resident_shot_fixture_position_restore_failed", before};
        if (resident_shots.seat.pawn.Get() != pawn || !current_resident_shooter())
            return {false, "native_resident_shot_fixture_scope_changed", before};

        auto* live_receiver = shot_receiver.Get();
        const auto updated = stock_local_magazine(live_receiver);
        const auto after = updated && updated->guid == expected ? ammo->GetPropertyValueInContainer(live_receiver) : -1;
        if (updated && after == before - 1 && updated->ammo->GetPropertyValueInContainer(updated->row) == after)
        {
            const int expected_round = direct_contact ?
                native_guest_item::direct_round_id(projectile_type, expected_births) : 0;
            auto expected_body = std::format("{}|{}|{}", guid, before, after);
            if (expected_round) expected_body.append(std::format("|{}", expected_round));
            const auto receipt = std::ranges::find(resident_shots.records, previous_sequence + 1, &ShotRecord::sequence);
            if (receipt != resident_shots.records.end() && receipt->kind == WeaponRecordKind::shot && receipt->births == expected_births &&
                receipt->body == expected_body)
                return {true, "stock resident primary input fired", before, after, receipt->sequence, receipt->births};
        }
        return {false, "native_resident_shot_fixture_debit_unverified", before, after};
    }

    void install_hooks()
    {
        install_resident_shot_hooks();
        if (!enabled() || installed.load(std::memory_order_acquire)) return;
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            intercept, {false, false, owner, STR("Route stock guest primary input")});
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& iteration, U::UObject* pawn, U::FFrame& frame, void*) {
                if (frame.Object() == pawn) intercept(iteration, pawn, frame.Node(), frame.Locals());
            }, {false, false, owner, STR("Route Blueprint guest primary input")});
        if (callbacks[0] == Hook::ERROR_ID || callbacks[1] == Hook::ERROR_ID)
        {
            uninstall_hooks();
            return;
        }
        protect_host_camera.store(host_enabled(), std::memory_order_release);
        installed.store(true, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        protect_host_camera.store(false, std::memory_order_release);
        clear_scope();
        uninstall_resident_shot_hooks();
        for (auto& callback : callbacks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        lua.register_function("SilverfishNativeGameWindowFocused", [](const Lua& state) {
            state.set_bool(state.get_stack_size() == 0 && U::IsInGameThreadRaw() && local_game_focused());
            return 1;
        });
        if (!enabled()) return;
        clear_scope();
        if (host_enabled())
        {
            lua.register_function("SilverfishSetNativeHostCameraScope", [](const Lua& lua) { return set_scope(lua, true); });
            lua.register_function("SilverfishTakeNativeHostCameraIntent", [](const Lua& lua) { return take(lua, true); });
            lua.register_function("SilverfishClearNativeHostCameraScope", [](const Lua&) { return clear(true); });
            if (fixtures(true))
            {
                lua.register_function("SilverfishProbeNativeHostCameraInput", [](const Lua& lua) { return probe(lua, true); });
                lua.register_function("SilverfishEquipNativeHostCameraFixture", equip_host_fixture);
            }
        }
        if (guest_enabled())
        {
            lua.register_function("SilverfishSetNativeGuestPrimaryScope", [](const Lua& lua) { return set_scope(lua, false); });
            lua.register_function("SilverfishTakeNativeGuestPrimaryIntent", [](const Lua& lua) { return take(lua, false); });
            lua.register_function("SilverfishPeekNativeGuestPrimaryIntent", [](const Lua& lua) { return take(lua, false, true); });
            lua.register_function("SilverfishCommitNativeGuestPrimaryInput", commit_guest_input);
            lua.register_function("SilverfishTakeNativeGuestMeleeInput", [](const Lua& lua) { return take_held(lua, true); });
            lua.register_function("SilverfishClearNativeGuestPrimaryScope", [](const Lua&) { return clear(false); });
            lua.register_function("SilverfishReadNativeGuestAim", read_aim);
            lua.register_function("SilverfishReadNativeGuestPumpTrigger", read_pump_trigger);
            if (fixtures(false))
            {
                lua.register_function("SilverfishProbeNativeGuestPrimaryInput", [](const Lua& lua) { return probe(lua, false); });
                lua.register_function("SilverfishProbeNativeGuestMeleeInput", [](const Lua& lua) { return probe_held(lua, true); });
            }
            if (held_enabled())
            {
                lua.register_function("SilverfishTakeNativeGuestHeldFireIntent", [](const Lua& lua) { return take_held(lua, false); });
                lua.register_function("SilverfishPeekNativeGuestHeldFireIntent", [](const Lua& lua) { return take_held(lua, false, true); });
                lua.register_function("SilverfishReadNativeGuestHeldFire", read_held);
                lua.register_function("SilverfishSampleNativeGuestHeldAim", sample_held_view);
                if (fixtures(false))
                    lua.register_function("SilverfishProbeNativeGuestHeldFire", [](const Lua& lua) { return probe_held(lua, false); });
            }
        }
    }

    void clear_scope()
    {
        generation.fetch_add(1, std::memory_order_acq_rel);
        if (!U::IsInGameThreadRaw()) return;
        retire_resident_shots();
        if (press.local_melee)
            silverfish::native_guest_melee::present_local_input(press.seat.pawn.Get(), press.seat.held.Get(), false);
        scope = {};
        press = {};
        head = count = 0;
        held = {};
        held_head = held_count = 0;
    }
}
