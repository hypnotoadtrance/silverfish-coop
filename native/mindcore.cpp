#include "mindcore.hpp"
#include "authored_pickup.hpp"
#include "guest_join.hpp"
#include "stock_quest_journal.hpp"
#include "weather_reflection.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <string_view>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace stock = silverfish::weather_reflection;
    namespace mindcore = silverfish::native_mindcore;
    namespace journal = silverfish::native_stock_quest_journal;
    using Lua = RC::LuaMadeSimple::Lua;
    using Address = std::uintptr_t;

    constexpr auto cradle_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.MindCore_Cradle_BP_C_1");
    constexpr auto cradle_type = STR("/Game/Classes/Actors/MindCore_Cradle_BP.MindCore_Cradle_BP_C");
    constexpr auto uploader_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.DataTape_Uploader_BP_C_1");
    constexpr auto uploader_type = STR("/Game/Classes/Actors/DataTape_Uploader_BP.DataTape_Uploader_BP_C");
    constexpr auto core_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.MindCore_BP_C_1");
    constexpr auto core_type = STR("/Game/Classes/Actors/MindCore_BP.MindCore_BP_C");
    constexpr auto downloader_path =
        STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.DataTape_DownloadStation_BP_C_1");
    constexpr auto downloader_type = STR("/Game/Classes/Actors/DataTape_DownloadStation_BP.DataTape_DownloadStation_BP_C");
    constexpr auto instructions_type = STR("/Game/Classes/Items/DataTapes/DataTape_DrillInstructions.DataTape_DrillInstructions_C");
    constexpr auto tape_path = STR("/Game/Classes/Items/DataTapes/DataTape_DrillTestResults.DataTape_DrillTestResults_C");
    constexpr auto tape_master = STR("/Game/Classes/Items/DataTapes/Item_DataTape_Master.Item_DataTape_Master_C");
    constexpr auto insert_path = STR("/Game/Classes/Actors/DataTape_Uploader_BP.DataTape_Uploader_BP_C:Insert_Tape");
    constexpr auto world_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P");
    constexpr auto lift_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.RailLift_BP_C_1");
    constexpr auto lift_type = STR("/Game/Classes/Actors/RailLift_BP.RailLift_BP_C");
    constexpr auto frame_type = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto capsule_type = STR("/Script/Engine.CapsuleComponent");
    constexpr auto box_type = STR("/Script/Engine.BoxComponent");
    constexpr std::string_view console_flag{"MC_007_Console"};

    template<class T> T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template<class T> T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* found = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return found && found->GetArrayDim() == 1 ? found : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* found = field<U::FObjectProperty>(owner, name);
        return found ? found->GetObjectPropertyValue(found->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool actor(U::UObject* candidate, const U::TCHAR* type, U::UWorld* world)
    {
        constexpr auto invalid = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!candidate || candidate->GetClassPrivate() != find<U::UClass>(type) || candidate->IsUnreachable() ||
            candidate->HasAnyFlags(invalid)) return false;
        auto* value = static_cast<U::AActor*>(candidate);
        auto* pending_kill = field<U::FBoolProperty>(value, STR("bActorIsBeingDestroyed"));
        return pending_kill && !pending_kill->GetPropertyValueInContainer(value) &&
            value->GetWorld() == world && value->GetLevel() == object(world, STR("PersistentLevel"));
    }

    U::UObject* component(U::UObject* parent, const U::TCHAR* name, const U::TCHAR* expected)
    {
        auto* value = object(parent, name);
        return stock::exact(value, expected) && value->GetOuterPrivate() == parent ? value : nullptr;
    }

    std::optional<int> role(U::UObject* value)
    {
        auto* property = stock::member<U::FByteProperty>(value, STR("Role"));
        return property ? std::optional<int>{property->GetPropertyValueInContainer(value)} : std::nullopt;
    }

    struct Scene
    {
        U::UObject *core{}, *cradle{}, *uploader{}, *frame{}, *mount{}, *capsule{};
        int stage{};
    };

    std::optional<Scene> scene(U::UWorld* world)
    {
        static const U::FName name{STR("DataSilo_01_P")};
        if (!world || world->GetFName() != name || world->GetPathName() != world_path) return {};
        Scene result;
        result.core = find<U::UObject>(core_path);
        result.cradle = find<U::UObject>(cradle_path);
        result.uploader = find<U::UObject>(uploader_path);
        if (!actor(result.core, core_type, world) || !actor(result.cradle, cradle_type, world) ||
            !actor(result.uploader, uploader_type, world) || object(result.cradle, STR("MindCore_Ref")) != result.core ||
            object(result.cradle, STR("TapeInserter_Ref")) != result.uploader) return {};
        result.frame = component(result.core, STR("PropMesh"), frame_type);
        result.mount = component(result.cradle, STR("SM_MindCoffin_Cradle"), frame_type);
        result.capsule = component(result.cradle, STR("Capsule"), capsule_type);
        auto* status = field<U::FIntProperty>(result.cradle, STR("Status"));
        auto* console = field<U::FNameProperty>(result.cradle, STR("ConsoleID"));
        if (!result.frame || !result.mount || !result.capsule || object(result.core, STR("RootComponent")) != result.frame ||
            object(result.capsule, STR("AttachParent")) != result.mount ||
            !component(result.cradle, STR("Button_Tape"), box_type) || !status || !console ||
            console->GetPropertyValueInContainer(result.cradle).ToString() != STR("MC_007_Console")) return {};
        result.stage = status->GetPropertyValueInContainer(result.cradle);
        return result.stage >= 0 && result.stage <= 2 ? std::optional{result} : std::nullopt;
    }

    std::optional<bool> simulating(U::UObject* component)
    {
        const auto result_offset = sizeof(U::FName);
        stock::Call call{component, STR("/Script/Engine.SceneComponent:IsSimulatingPhysics"), 2, result_offset + 1};
        auto* result = call.param<U::FBoolProperty>(STR("ReturnValue"), result_offset, 1, true);
        if (!result || !call.param<U::FNameProperty>(STR("BoneName"), 0, sizeof(U::FName))) return {};
        const U::FName none;
        call.copy_at(0, none);
        call.invoke(component);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    bool physics_mounted(const Scene& current)
    {
        stock::Call read{current.mount, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, 24};
        auto* result = read.param<U::FStructProperty>(STR("ReturnValue"), 0, 24, true);
        if (!result || result->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
            simulating(current.frame) != false) return false;
        read.invoke(current.mount);
        std::array<double, 3> mount{};
        std::memcpy(mount.data(), read.data.data(), sizeof(mount));
        auto location = static_cast<U::AActor*>(current.core)->K2_GetActorLocation();
        const auto distance = std::hypot(location.GetX() - mount[0], location.GetY() - mount[1], location.GetZ() - mount[2]);
        return std::isfinite(distance) && distance <= 12.;
    }

    bool enable_core_replication(U::UObject* core)
    {
        const auto replicated = stock::flag(core, STR("bReplicates"));
        const auto movement = stock::flag(core, STR("bReplicateMovement"));
        if (!replicated || !movement || stock::flag(core, STR("bNetLoadOnClient")) != true) return false;
        if (*replicated && *movement) return true;
        stock::Call replicate{core, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
        stock::Call moves{core, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
        if (!replicate.set_bool(STR("bInReplicates"), 0, true) || !moves.set_bool(STR("bInReplicateMovement"), 0, true))
            return false;
        if (!*replicated) replicate.invoke(core);
        if (stock::flag(core, STR("bReplicates")) == true && !*movement) moves.invoke(core);
        if (stock::flag(core, STR("bReplicates")) == true && stock::flag(core, STR("bReplicateMovement")) == true)
        {
            stock::invoke_empty(core, STR("/Script/Engine.Actor:ForceNetUpdate"));
            return true;
        }
        if (stock::flag(core, STR("bReplicateMovement")) != movement &&
            moves.set_bool(STR("bInReplicateMovement"), 0, *movement)) moves.invoke(core);
        if (stock::flag(core, STR("bReplicates")) != replicated &&
            replicate.set_bool(STR("bInReplicates"), 0, *replicated)) replicate.invoke(core);
        return false;
    }

    bool suppress_cradle_sensor(U::UObject* capsule)
    {
        if (stock::flag(capsule, STR("bGenerateOverlapEvents")) == false) return true;
        stock::Call events{capsule, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        if (!events.set_bool(STR("bInGenerateOverlapEvents"), 0, false)) return false;
        events.invoke(capsule);
        return stock::flag(capsule, STR("bGenerateOverlapEvents")) == false;
    }

    void reconcile_deck_attachment(U::UWorld* world, const Scene& current)
    {
        if (current.stage || role(current.core) != 1 || object(current.frame, STR("AttachParent")) ||
            stock::flag(current.core, STR("bReplicateMovement")) != true || simulating(current.frame) != false) return;
        auto* property = field<U::FStructProperty>(current.core, STR("AttachmentReplication"));
        auto* type = find<U::UScriptStruct>(STR("/Script/Engine.RepAttachment"));
        if (!property || !type || property->GetStruct().Get() != type) return;
        const auto* data = property->ContainerPtrToValuePtr<void>(current.core);
        auto* platform = stock::field<U::FObjectProperty>(type, STR("AttachParent"));
        auto* parent = stock::field<U::FObjectProperty>(type, STR("AttachComponent"));
        if (!platform || !parent) return;
        auto* lift = platform->GetObjectPropertyValue(platform->ContainerPtrToValuePtr<void>(data));
        auto* deck = parent->GetObjectPropertyValue(parent->ContainerPtrToValuePtr<void>(data));
        if (lift != find<U::UObject>(lift_path) || !actor(lift, lift_type, world) || role(lift) != 1 ||
            !deck || deck != component(lift, STR("SM_Prop_Elevator_01"), frame_type)) return;
        stock::invoke_empty(current.core, STR("/Script/Engine.Actor:OnRep_AttachmentReplication"));
    }

    bool exact_recipe(U::UObject* uploader, U::UObject* cradle, U::UClass* tape)
    {
        auto* field_map = field<U::FMapProperty>(uploader, STR("Tape_OutPuts"));
        auto* key = field_map ? U::CastField<U::FClassProperty>(field_map->GetKeyProp()) : nullptr;
        auto* value = field_map ? U::CastField<U::FObjectProperty>(field_map->GetValueProp()) : nullptr;
        auto* base = key ? key->GetMetaClass().Get() : nullptr;
        if (!key || !value || !tape || !base || !tape->IsChildOf(base) || key->GetOffset_Internal() != 0 ||
            key->GetSize() != sizeof(void*) ||
            value->GetSize() != sizeof(void*) || !value->GetPropertyClass().Get() ||
            !cradle->IsA(value->GetPropertyClass().Get())) return false;
        const auto layout = U::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return false;
        auto* map = field_map->ContainerPtrToValuePtr<U::FScriptMap>(uploader);
        if (!map || map->Num() != 1 || map->GetMaxIndex() < 1 || map->GetMaxIndex() > 16) return false;
        for (int index = 0; index < map->GetMaxIndex(); ++index)
        {
            if (!map->IsValidIndex(index)) continue;
            const auto* entry = static_cast<const std::byte*>(map->GetData(index, layout));
            return entry && key->GetObjectPropertyValue(entry) == tape &&
                value->GetObjectPropertyValue(entry + layout.ValueOffset) == cradle;
        }
        return false;
    }

    bool stock_stage(U::UObject* cradle, U::UObject* canonical, int requested)
    {
        auto* status = field<U::FIntProperty>(cradle, STR("Status"));
        auto* console = field<U::FNameProperty>(cradle, STR("ConsoleID"));
        const U::FName expected{STR("MC_007_Console"), U::FNAME_Find};
        if (!status || !console || expected.IsNone() || console->GetSize() != sizeof(U::FName) ||
            status->GetPropertyValueInContainer(cradle) != requested ||
            *console->ContainerPtrToValuePtr<U::FName>(cradle) != expected) return false;
        auto* flags = field<U::FMapProperty>(canonical, STR("Flags"));
        auto* key = flags ? U::CastField<U::FNameProperty>(flags->GetKeyProp()) : nullptr;
        auto* value = flags ? U::CastField<U::FIntProperty>(flags->GetValueProp()) : nullptr;
        if (!key || !value || key->GetSize() != sizeof(U::FName) || key->GetOffset_Internal() != 0 ||
            value->GetSize() != sizeof(std::int32_t) || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
        const auto layout = U::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return false;
        auto* map = flags->ContainerPtrToValuePtr<U::FScriptMap>(canonical);
        if (!map || map->Num() < 1 || map->Num() > map->GetMaxIndex() || map->GetMaxIndex() > 4096) return false;
        const auto* found = map->FindValue(&expected, layout, [&](const void* raw) { return key->GetValueTypeHash(raw); },
            [&](const void* a, const void* b) { return key->Identical(a, b); });
        return found && value->GetPropertyValue(found) == requested;
    }

    bool exact_call(U::UObject* owner, U::UFunction* function, U::FClassProperty*& input)
    {
        input = field<U::FClassProperty>(function, STR("DataTape"));
        return function && function->GetOuterPrivate() == owner->GetClassPrivate() &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && function->GetNumParms() == 1 &&
            function->GetParmsSize() == sizeof(void*) && !function->GetReturnProperty() && input &&
            input->HasAnyPropertyFlags(U::CPF_Parm) &&
            !input->HasAnyPropertyFlags(U::CPF_ReturnParm | U::CPF_OutParm) && input->GetOffset_Internal() == 0 &&
            input->GetSize() == sizeof(void*) && input->GetMetaClass().Get() == find<U::UClass>(tape_master);
    }

    template<bool Dispatch>
    int results(const Lua& lua)
    {
        const auto report = [&](bool ok, std::string_view reason)
        {
            lua.set_bool(ok);
            lua.set_string(reason);
            return 2;
        };
        if (lua.get_stack_size() != 4 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) ||
            !lua.is_string(4)) return report(false, "native_mindcore_refused_arguments");
        const auto pawn = lua.get_integer();
        const auto detached = lua.get_integer();
        const auto canonical = lua.get_integer();
        const auto guid = lua.get_string();
        if (pawn <= 0 || detached <= 0 || canonical <= 0) return report(false, "native_mindcore_refused_arguments");
        auto* world = silverfish::native_authored_pickup::qualify_mindcore_results(
            static_cast<Address>(pawn), static_cast<Address>(detached), static_cast<Address>(canonical), guid);
        if (!world) return report(false, "native_mindcore_refused_tape_owner");

        auto* cradle = find<U::UObject>(cradle_path);
        auto* uploader = find<U::UObject>(uploader_path);
        auto* core = find<U::UObject>(core_path);
        auto* tape = find<U::UClass>(tape_path);
        auto* function = find<U::UFunction>(insert_path);
        U::FClassProperty* input{};
        auto* stock = reinterpret_cast<U::UObject*>(static_cast<Address>(canonical));
        if (!actor(cradle, cradle_type, world) || !actor(uploader, uploader_type, world) || !actor(core, core_type, world) ||
            object(cradle, STR("MindCore_Ref")) != core || object(cradle, STR("TapeInserter_Ref")) != uploader ||
            (!stock_stage(cradle, stock, 1) && (Dispatch || !stock_stage(cradle, stock, 2))) ||
            !exact_recipe(uploader, cradle, tape) || !exact_call(uploader, function, input))
            return report(false, "native_mindcore_refused_stock_upload_unqualified");

        if constexpr (!Dispatch) return report(true, "stock_results_in_backpack");
        alignas(void*) std::array<std::byte, sizeof(void*)> arguments{};
        input->SetObjectPropertyValue(input->ContainerPtrToValuePtr<void>(arguments.data()), tape);
        uploader->ProcessEvent(function, arguments.data());
        const auto* still_owned = silverfish::native_authored_pickup::qualify_mindcore_results(
            static_cast<Address>(pawn), static_cast<Address>(detached), static_cast<Address>(canonical), guid);
        return still_owned == world ? report(true, "stock_insert_dispatched") :
            report(false, "mutation_unverified_native_mindcore_tape_custody");
    }
}

namespace silverfish::native_mindcore
{
    std::optional<SceneState> observe_resident_host(const Seat& seat)
    {
        if (!U::IsInGameThreadRaw() || seat.server) return {};
        const auto current = scene(seat.world);
        if (!current || !native_stock_door::qualified_seat(seat) || role(current->core) != 3 ||
            role(current->cradle) != 3 || journal::save_flag(seat.save, console_flag) != current->stage ||
            !enable_core_replication(current->core)) return {};
        const bool installed = physics_mounted(*current);
        struct Visit
        {
            U::FWeakObjectPtr world, core, canonical;
            bool installed{};
        };
        static thread_local Visit last;
        if (last.world.Get() != seat.world || last.core.Get() != current->core || last.canonical.Get() != seat.save ||
            last.installed != installed)
        {
            stock::invoke_empty(current->core, STR("/Script/Engine.Actor:ForceNetUpdate"));
            last = {seat.world, current->core, seat.save, installed};
        }
        return SceneState{current->stage, installed};
    }

    bool observe_resident_guest(const Seat& seat)
    {
        if (!U::IsInGameThreadRaw() || !seat.server) return false;
        const auto current = scene(seat.world);
        if (!current || !native_stock_door::qualified_seat(seat) || !suppress_cradle_sensor(current->capsule))
            return false;
        reconcile_deck_attachment(seat.world, *current);
        return true;
    }

    bool guard_resident_guest_overlap(U::UWorld* world, U::UObject* cradle, U::UObject* capsule, U::UObject* other)
    {
        if (!U::IsInGameThreadRaw() || !native_guest_join::ordinary_active()) return false;
        auto* driver = stock::object_field(world, STR("NetDriver"));
        auto* server = stock::object_field(driver, STR("ServerConnection"));
        if (!stock::live(server) || stock::object_field(driver, STR("World")) != world ||
            stock::object_field(server, STR("Driver")) != driver) return false;
        const auto current = scene(world);
        if (!current || current->cradle != cradle || current->capsule != capsule || current->core != other) return false;
        // This callback can arrive before the ordinary guest pawn binds. Keep the
        // current overlap from mounting a local Core copy before disabling the sensor.
        suppress_cradle_sensor(capsule);
        return true;
    }

    std::string scene_row(const SceneState& state)
    {
        const auto level = ".DataSilo_01_P:PersistentLevel.";
        return std::format("native-mindcore-scene\t{}\tMindCore_Cradle_BP_C {}{}MindCore_Cradle_BP_C_1\t"
            "DataTape_Uploader_BP_C {}{}DataTape_Uploader_BP_C_1\tMindCore_BP_C {}{}MindCore_BP_C_1\t{}\t{}\t{}\n",
            map, map, level, map, level, map, level, console_flag, state.stage, int(state.installed));
    }

    TapeResult resident_tape(const Seat& seat, U::UObject* guest, U::UObject* save,
        std::string_view operation, std::string_view guid)
    {
        namespace inventory = silverfish::native_authored_pickup;
        if (seat.server || !native_stock_door::qualified_guest(seat, guest, save) ||
            inventory::qualify_resident_mindcore_results(guest, save, seat.save, guid) != seat.world)
            return {"native_mindcore_refused_guest_results_unverified"};
        const auto current = scene(seat.world);
        if (!current || !physics_mounted(*current) || !stock_stage(current->cradle, seat.save, current->stage))
            return {"native_mindcore_refused_console_not_installed"};
        auto* box = component(current->cradle, STR("Button_Tape"), box_type);
        auto* range = field<U::FDoubleProperty>(guest, STR("InteractionRange"));
        stock::Call point{box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, 24};
        auto* output = point.param<U::FStructProperty>(STR("ReturnValue"), 0, 24, true);
        if (!range || !output || output->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")))
            return {"native_mindcore_refused_console_unreachable"};
        const auto reach = range->GetPropertyValueInContainer(guest);
        point.invoke(box);
        std::array<double, 3> target{};
        std::memcpy(target.data(), point.data.data(), sizeof(target));
        auto origin = static_cast<U::AActor*>(guest)->K2_GetActorLocation();
        const auto distance = std::hypot(target[0] - origin.GetX(), target[1] - origin.GetY(), target[2] - origin.GetZ());
        if (operation != "verify" && (!std::isfinite(distance) || !(reach > 0 && reach <= 1000.) || distance > reach))
            return {"native_mindcore_refused_console_unreachable"};
        auto* tape = find<U::UClass>(tape_path);
        auto* function = find<U::UFunction>(insert_path);
        U::FClassProperty* input{};
        if (!exact_recipe(current->uploader, current->cradle, tape) || !exact_call(current->uploader, function, input) ||
            (operation == "upload" && current->stage != 1) || (operation == "verify" && current->stage != 2) ||
            (operation == "preflight" && current->stage < 1))
            return {"native_mindcore_refused_stock_upload_unqualified"};
        if (operation == "verify" || operation == "preflight") return {"owned", current->stage};
        if (operation != "upload") return {"native_mindcore_refused_arguments"};
        alignas(void*) std::array<std::byte, sizeof(void*)> arguments{};
        input->SetObjectPropertyValue(input->ContainerPtrToValuePtr<void>(arguments.data()), tape);
        current->uploader->ProcessEvent(function, arguments.data());
        if (inventory::qualify_resident_mindcore_results(guest, save, seat.save, guid) != seat.world)
            return {"mutation_unverified_native_mindcore_tape_custody"};
        return {"dispatched", current->stage};
    }

    U::AActor* qualified_instructions_cradle(U::UWorld* world, U::UObject* canonical, U::UObject* station)
    {
        auto* cradle = find<U::AActor>(cradle_path);
        auto* core = find<U::AActor>(core_path);
        if (station != find<U::UObject>(downloader_path) || !actor(station, downloader_type, world) ||
            !actor(cradle, cradle_type, world) || !actor(core, core_type, world) ||
            object(cradle, STR("MindCore_Ref")) != core || object(cradle, STR("Tape_Downloader")) != station ||
            !stock_stage(cradle, canonical, 2)) return nullptr;
        auto* product = find<U::UClass>(instructions_type);
        auto* database = field<U::FArrayProperty>(station, STR("Tapes_DataBase"));
        auto* entry = database ? U::CastField<U::FClassProperty>(database->GetInner()) : nullptr;
        auto* base = entry ? entry->GetMetaClass().Get() : nullptr;
        if (!product || !base || !product->IsChildOf(base)) return nullptr;
        U::FScriptArrayHelper rows(database, database->ContainerPtrToValuePtr<void>(station));
        return rows.Num() == 1 && entry->GetObjectPropertyValue(rows.GetRawPtr(0)) == product ? cradle : nullptr;
    }

    void register_lua(Lua& lua)
    {
        lua.register_function("SilverfishReadNativeMindCoreResults", results<false>);
        lua.register_function("SilverfishUploadNativeMindCoreResults", results<true>);
    }
}
