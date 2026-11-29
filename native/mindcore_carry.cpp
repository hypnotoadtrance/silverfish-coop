#include "mindcore_carry.hpp"
#include "guest_regen.hpp"
#include "interaction_input.hpp"
#include "mindcore.hpp"
#include "stock_wallet.hpp"
#include "weather_reflection.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace native = silverfish::native_mindcore_carry;
    namespace stock = silverfish::weather_reflection;
    namespace Hooks = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hooks::TCallbackIterationData<void>;
    using Address = std::uintptr_t;
    using Clock = std::chrono::steady_clock;
    using Rotator = std::array<double, 3>;
    using Point = std::array<double, 3>;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto world_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P");
    constexpr auto core_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.MindCore_BP_C_1");
    constexpr auto cradle_path = STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.MindCore_Cradle_BP_C_1");
    constexpr auto core_class = STR("/Game/Classes/Actors/MindCore_BP.MindCore_BP_C");
    constexpr auto cradle_class = STR("/Game/Classes/Actors/MindCore_Cradle_BP.MindCore_Cradle_BP_C");
    constexpr auto pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto handle_class = STR("/Script/Engine.PhysicsHandleComponent");
    constexpr auto primitive_class = STR("/Script/Engine.PrimitiveComponent");
    constexpr auto vector_location = STR("/Script/CoreUObject.Vector");
    constexpr auto vector_rotation = STR("/Script/CoreUObject.Rotator");
    constexpr auto pickup_action = STR("/Game/Classes/Player/Player_Inputs/IA_PickUp.IA_PickUp");
    constexpr auto pickup_event = STR("InpActEvt_IA_PickUp_K2Node_EnhancedInputActionEvent_6");
    constexpr auto interact_action = STR("/Game/Classes/Player/Player_Inputs/IA_Interact.IA_Interact");
    constexpr auto interact_event = STR("InpActEvt_IA_Interact_K2Node_EnhancedInputActionEvent_19");
    constexpr auto overlap_event =
        STR("BndEvt__MindCore_Cradle_BP_Capsule_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature");
    constexpr auto timeout = std::chrono::milliseconds(950);
    // Authority updates pass through the authenticated link and the game-thread mailbox.
    constexpr auto authority_timeout = std::chrono::seconds(2);
    constexpr auto max_serial = (std::uint64_t{1} << 53) - 1;
    constexpr double carrier_reach = 375;

    enum class Input { none, interact, pickup };
    enum class Action { grab, release, hold };

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* value = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    template <typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset)
    {
        auto* value = field<T>(function, name);
        return value && value->HasAnyPropertyFlags(U::CPF_Parm) && value->GetOffset_Internal() == offset &&
            offset + value->GetSize() <= function->GetParmsSize() ? value : nullptr;
    }

    U::UObject* object(U::FObjectProperty* property, const void* container)
    {
        return property && container ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(container)) : nullptr;
    }

    U::UObject* object(U::UObject* container, const U::TCHAR* name)
    {
        return object(field<U::FObjectProperty>(container, name), container);
    }

    bool live(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(excluded);
    }

    bool exact(U::UObject* value, const U::TCHAR* path)
    {
        return live(value) && value->GetClassPrivate() == find<U::UClass>(path);
    }

    bool flag(U::UObject* value, const U::TCHAR* name, bool expected)
    {
        auto* property = field<U::FBoolProperty>(value, name);
        return property && property->GetPropertyValueInContainer(value) == expected;
    }

    bool actor(U::UObject* value, U::UWorld* world)
    {
        return live(value) && static_cast<U::AActor*>(value)->GetWorld() == world &&
            flag(value, STR("bActorIsBeingDestroyed"), false);
    }

    bool role(U::UObject* value, int desired)
    {
        auto* property = field<U::FByteProperty>(value, STR("Role"));
        return property && property->GetPropertyValueInContainer(value) == desired;
    }

    bool component(U::UObject* value, U::UObject* parent, const U::TCHAR* path)
    {
        return exact(value, path) && value->GetOuterPrivate() == parent;
    }

    Address address(const U::UObject* value) { return reinterpret_cast<Address>(value); }

    U::UFunction* script(const U::TCHAR* path, const U::TCHAR* name)
    {
        const auto qualified = RC::StringType{path} + STR(":") + name;
        auto* function = find<U::UFunction>(qualified.c_str());
        return function && function->GetOuterPrivate() == find<U::UClass>(path) &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? function : nullptr;
    }

    bool no_args(U::UFunction* function)
    {
        return function && !function->GetReturnProperty() && function->GetNumParms() == 0 && function->GetParmsSize() == 0;
    }

    bool enabled()
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), "SILVERFISH_COOP_NATIVE_ZONE") == 0 &&
            size == value.size() && value[0] == '1';
    }

    struct Scene
    {
        U::UWorld* world{};
        U::UObject *core{}, *cradle{}, *mesh{}, *capsule{}, *game{}, *driver{};

        bool bind()
        {
            world = find<U::UWorld>(world_path);
            core = find<U::UObject>(core_path);
            cradle = find<U::UObject>(cradle_path);
            if (!live(world) || !exact(core, core_class) || !exact(cradle, cradle_class) ||
                !actor(core, world) || !actor(cradle, world)) return false;
            auto* level = object(world, STR("PersistentLevel"));
            if (!live(level) || static_cast<U::AActor*>(core)->GetLevel() != level ||
                static_cast<U::AActor*>(cradle)->GetLevel() != level ||
                object(cradle, STR("MindCore_Ref")) != core) return false;
            mesh = object(core, STR("PropMesh"));
            capsule = object(cradle, STR("Capsule"));
            game = object(world, STR("OwningGameInstance"));
            driver = object(world, STR("NetDriver"));
            auto* console = field<U::FNameProperty>(cradle, STR("ConsoleID"));
            const U::FName expected{STR("MC_007_Console"), U::FNAME_Find};
            return component(mesh, core, STR("/Script/Engine.StaticMeshComponent")) &&
                object(core, STR("RootComponent")) == mesh &&
                component(capsule, cradle, STR("/Script/Engine.CapsuleComponent")) && console && !expected.IsNone() &&
                *console->ContainerPtrToValuePtr<U::FName>(cradle) == expected &&
                exact(game, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C")) &&
                live(driver) && object(driver, STR("World")) == world && field<U::FObjectProperty>(driver, STR("ServerConnection"));
        }

        bool dormant() const
        {
            auto* status = field<U::FIntProperty>(cradle, STR("Status"));
            return status && status->GetPropertyValueInContainer(cradle) == 0;
        }

        bool authority() const
        {
            return role(core, 3) && role(cradle, 3) && !object(driver, STR("ServerConnection"));
        }
    };

    std::optional<U::UObject*> grabbed(U::UObject* handle)
    {
        auto* fn = find<U::UFunction>(STR("/Script/Engine.PhysicsHandleComponent:GetGrabbedComponent"));
        auto* result = fn ? U::CastField<U::FObjectProperty>(fn->GetReturnProperty()) : nullptr;
        if (!live(handle) || !result || fn->GetOuterPrivate() != find<U::UClass>(handle_class) ||
            !fn->HasAnyFunctionFlags(U::FUNC_Native) || result->GetOffset_Internal() != 0 ||
            fn->GetNumParms() != 1 || fn->GetParmsSize() != sizeof(U::UObject*)) return {};
        U::UObject* component{};
        handle->ProcessEvent(fn, &component);
        return component;
    }

    bool free_hands(U::UObject* pawn)
    {
        auto* handle = object(pawn, STR("PhysicsHandle"));
        return component(handle, pawn, handle_class) && field<U::FObjectProperty>(pawn, STR("HeldObject")) &&
            !object(pawn, STR("HeldObject")) && grabbed(handle) == static_cast<U::UObject*>(nullptr);
    }

    bool focus(U::UObject* pawn, U::UObject* core)
    {
        auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        auto* distance = field<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        if (!range || !distance || !field<U::FObjectProperty>(pawn, STR("InteractionTarget_Component")) ||
            object(pawn, STR("InteractionTarget_Component")) || object(pawn, STR("ActorBeingLookedAt")) != core) return false;
        const auto limit = range->GetPropertyValueInContainer(pawn);
        const auto target = distance->GetPropertyValueInContainer(pawn);
        return std::isfinite(limit) && limit > 0 && limit <= 1000 && target > 0 && target < limit;
    }

    bool standing(U::UObject* pawn)
    {
        return flag(pawn, STR("Dead"), false);
    }

    bool living_save(U::UObject* save)
    {
        auto* hp = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        const auto value = hp ? hp->GetPropertyValueInContainer(save) : 0.0;
        return std::isfinite(value) && value > 0;
    }

    U::UObject* host_pawn(const Scene& scene)
    {
        auto* host = object(scene.game, STR("As Player FP"));
        auto* controller = object(host, STR("Controller"));
        auto* player = object(controller, STR("Player"));
        return exact(host, pawn_class) && actor(host, scene.world) && role(host, 3) &&
            exact(controller, controller_class) && actor(controller, scene.world) && role(controller, 3) &&
            exact(player, STR("/Script/Engine.LocalPlayer")) && object(player, STR("PlayerController")) == controller &&
            object(controller, STR("Pawn")) == host && object(host, STR("Save")) == object(scene.game, STR("SaveSlot_Ref"))
            ? host : nullptr;
    }

    struct Functions
    {
        U::UFunction *grab{}, *hold{}, *stats{};
        U::FBoolProperty *throwing{}, *dropping{}, *pickup{};

        bool bind()
        {
            grab = script(pawn_class, STR("Grab_Release_Object"));
            hold = script(pawn_class, STR("HoldObject"));
            stats = script(pawn_class, STR("ApplyDynamicStats"));
            throwing = parameter<U::FBoolProperty>(grab, STR("Throw"), 0);
            dropping = parameter<U::FBoolProperty>(grab, STR("Drop"), 1);
            pickup = parameter<U::FBoolProperty>(grab, STR("PickUp_Items"), 2);
            return throwing && dropping && pickup && grab->GetNumParms() == 3 &&
                grab->GetParmsSize() >= 3 && grab->GetParmsSize() <= 4 &&
                !grab->GetReturnProperty() && no_args(hold) && no_args(stats);
        }

        void invoke(U::UObject* pawn, Action action) const
        {
            if (action == Action::hold)
            {
                pawn->ProcessEvent(hold, nullptr);
                return;
            }
            std::array<std::byte, 4> params{};
            dropping->SetPropertyValueInContainer(params.data(), action == Action::release);
            pawn->ProcessEvent(grab, params.data());
        }
    };

    std::optional<Rotator> rotation(U::UObject* camera, bool relative)
    {
        auto* function = relative ? nullptr : find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"));
        auto* property = relative ? field<U::FStructProperty>(camera, STR("RelativeRotation"))
            : function ? U::CastField<U::FStructProperty>(function->GetReturnProperty()) : nullptr;
        if (!property || property->GetStruct().Get() != find<U::UScriptStruct>(vector_rotation) ||
            property->GetSize() != sizeof(Rotator)) return {};
        Rotator value{};
        if (relative) std::memcpy(value.data(), property->ContainerPtrToValuePtr<void>(camera), sizeof(value));
        else
        {
            if (function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(value) ||
                property->GetOffset_Internal() != 0 || !function->HasAnyFunctionFlags(U::FUNC_Native)) return {};
            camera->ProcessEvent(function, value.data());
        }
        for (const auto angle : value) if (!std::isfinite(angle)) return {};
        return value;
    }

    bool same_rotation(const std::optional<Rotator>& actual, const Rotator& expected)
    {
        if (!actual) return false;
        for (std::size_t i = 0; i < expected.size(); ++i)
            if (std::abs(std::remainder((*actual)[i] - expected[i], 360.0)) > .05) return false;
        return true;
    }

    bool set_rotation(U::UObject* camera, const Rotator& rotation, bool relative)
    {
        auto* function = find<U::UFunction>(relative ? STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation")
            : STR("/Script/Engine.SceneComponent:K2_SetWorldRotation"));
        auto* value = parameter<U::FStructProperty>(function, STR("NewRotation"), 0);
        auto* hit = parameter<U::FStructProperty>(function, STR("SweepHitResult"), 0x20);
        auto* sweep = parameter<U::FBoolProperty>(function, STR("bSweep"), 0x18);
        auto* teleport = parameter<U::FBoolProperty>(function, STR("bTeleport"), 0x118);
        alignas(16) std::array<std::byte, 512> params{};
        if (!value || value->GetStruct().Get() != find<U::UScriptStruct>(vector_rotation) || value->GetSize() != sizeof(rotation) ||
            !hit || hit->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !hit->HasAnyPropertyFlags(U::CPF_OutParm) || !sweep || !teleport ||
            function->GetOuterPrivate() != find<U::UClass>(STR("/Script/Engine.SceneComponent")) ||
            !function->HasAnyFunctionFlags(U::FUNC_Native) || function->GetNumParms() != 4 ||
            function->GetReturnProperty() || function->GetParmsSize() > params.size()) return false;
        hit->InitializeValue_InContainer(params.data());
        std::memcpy(value->ContainerPtrToValuePtr<void>(params.data()), rotation.data(), sizeof(rotation));
        sweep->SetPropertyValueInContainer(params.data(), false);
        teleport->SetPropertyValueInContainer(params.data(), true);
        camera->ProcessEvent(function, params.data());
        hit->DestroyValue_InContainer(params.data());
        return true;
    }

    bool carrier_target_in_range(U::UObject* pawn, const Point& target)
    {
        auto origin = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
        const auto x = target[0] - origin.GetX(), y = target[1] - origin.GetY(), z = target[2] - origin.GetZ();
        return x * x + y * y + z * z <= carrier_reach * carrier_reach;
    }

    bool set_carrier_target(U::UObject* handle, const Point& position, double yaw)
    {
        auto* set = find<U::UFunction>(STR("/Script/Engine.PhysicsHandleComponent:SetTargetLocationAndRotation"));
        auto* get = find<U::UFunction>(STR("/Script/Engine.PhysicsHandleComponent:GetTargetLocationAndRotation"));
        const auto schema = [](U::UFunction* function, const U::TCHAR* location_name, const U::TCHAR* rotation_name,
                               bool output) {
            auto* location = parameter<U::FStructProperty>(function, location_name, 0);
            auto* rotation = parameter<U::FStructProperty>(function, rotation_name, sizeof(Point));
            return location && rotation && function->GetOuterPrivate() == find<U::UClass>(handle_class) &&
                function->HasAnyFunctionFlags(U::FUNC_Native) && function->GetNumParms() == 2 &&
                !function->GetReturnProperty() && function->GetParmsSize() == sizeof(Point) + sizeof(Rotator) &&
                location->GetStruct().Get() == find<U::UScriptStruct>(vector_location) &&
                rotation->GetStruct().Get() == find<U::UScriptStruct>(vector_rotation) &&
                location->GetSize() == sizeof(Point) && rotation->GetSize() == sizeof(Rotator) &&
                location->HasAnyPropertyFlags(U::CPF_OutParm) == output &&
                rotation->HasAnyPropertyFlags(U::CPF_OutParm) == output;
        };
        if (!schema(set, STR("NewLocation"), STR("NewRotation"), false) ||
            !schema(get, STR("TargetLocation"), STR("TargetRotation"), true)) return false;

        struct Target
        {
            Point position;
            Rotator rotation;
        };
        const Rotator upright{0, yaw, 0};
        Target args{position, upright};
        handle->ProcessEvent(set, &args);
        Target actual{};
        handle->ProcessEvent(get, &actual);
        for (std::size_t axis = 0; axis < position.size(); ++axis)
            if (!std::isfinite(actual.position[axis]) || std::abs(actual.position[axis] - position[axis]) > .05)
                return false;
        for (const auto angle : actual.rotation) if (!std::isfinite(angle)) return false;
        return same_rotation(actual.rotation, upright);
    }

    struct CollisionChannels
    {
        U::UFunction* get{};
        U::UFunction* set{};

        static U::UFunction* function(const U::TCHAR* path, const U::TCHAR* name, bool returns)
        {
            auto* fn = find<U::UFunction>(path);
            auto* channel = parameter<U::FByteProperty>(fn, STR("Channel"), 0);
            auto* response = parameter<U::FByteProperty>(fn, name, 1);
            return channel && response && channel->GetSize() == 1 && response->GetSize() == 1 &&
                fn->GetOuterPrivate() == find<U::UClass>(primitive_class) && fn->HasAnyFunctionFlags(U::FUNC_Native) &&
                fn->GetNumParms() == 2 && fn->GetParmsSize() == 2 && response->HasAnyPropertyFlags(U::CPF_ReturnParm) == returns
                ? fn : nullptr;
        }

        bool bind()
        {
            get = function(STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), STR("ReturnValue"), true);
            set = function(STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), STR("NewResponse"), false);
            return get && set;
        }

        std::uint8_t read(U::UObject* mesh, std::uint8_t index) const
        {
            std::array args{index, std::uint8_t{0xff}};
            mesh->ProcessEvent(get, args.data());
            return args[1];
        }

        void write(U::UObject* mesh, std::uint8_t index, std::uint8_t response) const
        {
            std::array args{index, response};
            mesh->ProcessEvent(set, args.data());
        }
    };

    struct CarrierCollision
    {
        U::FWeakObjectPtr mesh{};
        std::uint32_t blocked{};
    };

    constexpr std::uint8_t overlap_response = 1;
    constexpr std::uint8_t block_response = 2;
    constexpr std::uint8_t collision_channel_count = 32;

    struct GuestInput
    {
        U::FWeakObjectPtr pawn{}, core{}, resident_world{}, resident_save{};
        Clock::time_point expires{};
        bool holder{};
        std::uint64_t pending{};
        Input input{};
        Action intent{};
        Rotator aim{};
    };
    GuestInput guest;
    std::uint64_t sequence{};

    struct Holder
    {
        U::FWeakObjectPtr pawn{}, save{}, canonical{}, core{}, cradle{}, handle{}, camera{};
        Clock::time_point expires{};
        Rotator look{};
        std::optional<CarrierCollision> collision{};

        bool same_scene(const Scene& scene) const
        {
            return core.Get() == scene.core && cradle.Get() == scene.cradle;
        }

        bool exact_seat(const Scene& scene) const
        {
            auto* p = pawn.Get();
            return p && same_scene(scene) && scene.authority() && actor(p, scene.world) && role(p, 3) &&
                exact(p, pawn_class) && live(save.Get()) && live(canonical.Get()) && save.Get() != canonical.Get() &&
                object(scene.game, STR("SaveSlot_Ref")) == canonical.Get() && object(p, STR("Save")) == save.Get() &&
                component(handle.Get(), p, handle_class) && object(p, STR("PhysicsHandle")) == handle.Get() &&
                component(camera.Get(), p, STR("/Script/Engine.CameraComponent")) && object(p, STR("Camera")) == camera.Get();
        }

        bool held(const Scene& scene) const
        {
            return exact_seat(scene) && object(pawn.Get(), STR("HeldObject")) == scene.core && grabbed(handle.Get()) == scene.mesh;
        }
    };
    std::optional<Holder> holder;
    struct ResidentAuthority
    {
        U::FWeakObjectPtr world, pawn, save;
        std::string lease;
        std::uint64_t sequence{};
        Rotator look{};
    };
    ResidentAuthority resident;
    U::FWeakObjectPtr managed_core{}, guarded_host{}, guarded_cradle{};
    Clock::time_point mount_fence{};
    std::string_view latest_state{"idle"}, latest_reason{"none"};
    Address receipt_pawn{};
    U::UObject *bracket_pawn{}, *pickup_pawn{}, *interact_pawn{};
    bool inside_overlap{};
    std::atomic<bool> installed{};
    std::array<Hooks::GlobalCallbackId, 4> hooks{Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID};
    U::FName grab_name{}, hold_name{}, stats_name{}, overlap_name{}, pickup_name{}, interact_name{}, hit_name{};

    bool trace_enabled()
    {
        static const bool enabled = [] {
            for (const auto* name : {L"SILVERFISH_COOP_HEADLESS", L"SILVERFISH_COOP_NATIVE_FIXTURES"})
            {
                wchar_t value[2]{};
                if (GetEnvironmentVariableW(name, value, 2) != 1 || value[0] != L'1') return false;
            }
            return true;
        }();
        return enabled;
    }

    std::string trace_frame(U::FFrame* frame)
    {
        auto* function = frame ? frame->Node() : nullptr;
        if (!live(function)) return "-";
        const auto name = RC::to_utf8_string(function->GetFullName());
        try
        {
            const auto& script = function->GetScript();
            const auto start = reinterpret_cast<Address>(script.GetData());
            const auto code = reinterpret_cast<Address>(frame->Code());
            const int size = script.Num();
            if (start && size > 0 && code >= start && code - start <= static_cast<Address>(size))
                return std::format("{}+0x{:x}", name, code - start);
        }
        catch (...) { /* The caller name is still available without a bytecode offset. */ }
        return name;
    }

    void trace_release(const Holder& current, std::string_view event, std::string_view detail,
                       U::FFrame* frame = nullptr) noexcept
    {
        if (!trace_enabled()) return;
        try
        {
            std::array<wchar_t, 4096> path{};
            const auto length = GetEnvironmentVariableW(L"SILVERFISH_COOP_BRIDGE", path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size()) return;
            const std::filesystem::path bridge(path.data());
            if (!bridge.is_absolute() || bridge.parent_path().filename() != L"game-bridge") return;
            std::ofstream stream(bridge / L"native-mindcore-release-trace.log", std::ios::app);
            if (!stream) return;
            const auto name = [](U::UObject* object) {
                return live(object) ? RC::to_utf8_string(object->GetFullName()) : std::string{"-"};
            };
            const auto position = [](U::UObject* actor, const U::TCHAR* type) {
                if (!exact(actor, type)) return std::string{"-"};
                auto p = static_cast<U::AActor*>(actor)->K2_GetActorLocation();
                return std::format("{:.2f},{:.2f},{:.2f}", p.GetX(), p.GetY(), p.GetZ());
            };
            auto* pawn = current.pawn.Get();
            auto* core = current.core.Get();
            auto* mesh = object(core, STR("PropMesh"));
            auto* parent = frame ? frame->PreviousFrame() : nullptr;
            auto* event_frame = parent ? parent->PreviousFrame() : nullptr;
            CollisionChannels channels;
            constexpr std::uint8_t pawn_channel = 2;
            const int pawn_response = component(mesh, core, STR("/Script/Engine.StaticMeshComponent")) && channels.bind()
                ? channels.read(mesh, pawn_channel) : -1;
            const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
            stream << std::format("{} {} detail={} holder=[{}] pawn_position=[{}] core=[{}] core_position=[{}] held_object=[{}] "
                                  "carrier_collision={} core_pawn_response={} callee=[{}] caller=[{}] event=[{}]\n",
                time, event, detail, name(pawn), position(pawn, pawn_class), name(core), position(core, core_class),
                name(object(pawn, STR("HeldObject"))), current.collision.has_value(), pawn_response,
                trace_frame(frame), trace_frame(parent), trace_frame(event_frame));
        }
        catch (...) { /* Diagnostics do not affect stock carry. */ }
    }

    bool available()
    {
        return installed.load(std::memory_order_acquire) && U::IsInGameThreadRaw();
    }

    void status(U::UObject* pawn, std::string_view state, std::string_view reason)
    {
        if (pawn) receipt_pawn = address(pawn);
        latest_state = state;
        latest_reason = reason;
    }

    bool enable_carrier_collision(const Scene& scene)
    {
        if (!holder) return false;
        if (holder->collision) return holder->collision->mesh.Get() == scene.mesh;
        CollisionChannels channels;
        if (!channels.bind()) return false;
        std::uint32_t blocked{};
        for (std::uint8_t index = 0; index < collision_channel_count; ++index)
        {
            // Leave visibility and camera traces alone. Physical contacts become
            // overlaps, so the normal Cradle sensor still sees the moving Core.
            if (index == 3 || index == 4) continue;
            const auto response = channels.read(scene.mesh, index);
            if (response > block_response) return false;
            if (response == block_response) blocked |= std::uint32_t{1} << index;
        }
        auto* pawn = holder->pawn.Get();
        holder->collision = CarrierCollision{scene.mesh, blocked};
        for (std::uint8_t index = 0; index < collision_channel_count; ++index)
        {
            if (!(blocked & (std::uint32_t{1} << index))) continue;
            channels.write(scene.mesh, index, overlap_response);
            // Updating overlap filters may synchronously mount and release it.
            if (!holder || holder->pawn.Get() != pawn || !holder->same_scene(scene)) return false;
            if (channels.read(scene.mesh, index) != overlap_response) return false;
        }
        return true;
    }

    bool restore_carrier_collision(const Holder& current)
    {
        if (!current.collision || !current.collision->blocked) return true;
        auto* mesh = current.collision->mesh.Get();
        auto* core = current.core.Get();
        if (!live(mesh)) return true;
        if (!exact(core, core_class) || !component(mesh, core, STR("/Script/Engine.StaticMeshComponent")) ||
            object(core, STR("RootComponent")) != mesh || !role(core, 3)) return false;
        CollisionChannels channels;
        if (!channels.bind()) return false;
        bool restored = true;
        for (std::uint8_t index = 0; index < collision_channel_count; ++index)
        {
            if (!(current.collision->blocked & (std::uint32_t{1} << index))) continue;
            const auto response = channels.read(mesh, index);
            if (response == block_response) continue;
            if (response == overlap_response) channels.write(mesh, index, block_response);
            if (channels.read(mesh, index) != block_response) restored = false;
        }
        return restored;
    }

    bool forget_holder(U::UObject* pawn, std::string_view state, std::string_view reason)
    {
        const auto previous = holder;
        holder.reset();
        if (previous && !restore_carrier_collision(*previous))
        {
            trace_release(*previous, "released", "mutation_unverified_stock_core_collision_restore");
            status(pawn, "fault", "mutation_unverified_stock_core_collision_restore");
            return false;
        }
        if (previous) trace_release(*previous, state, reason);
        status(pawn, state, reason);
        return true;
    }

    bool run_stock(const Functions& functions, const Holder& current, Action action)
    {
        auto* pawn = current.pawn.Get();
        if (!pawn || bracket_pawn) return false;
        if (action == Action::release)
        {
            bracket_pawn = pawn;
            functions.invoke(pawn, action);
            bracket_pawn = nullptr;
            return true;
        }
        auto* camera = current.camera.Get();
        const auto saved = rotation(camera, true);
        if (!saved) return false;
        const bool aimed = set_rotation(camera, current.look, false) &&
            same_rotation(rotation(camera, false), current.look);
        if (aimed)
        {
            bracket_pawn = pawn;
            functions.invoke(pawn, action);
            bracket_pawn = nullptr;
        }
        const bool restored = set_rotation(camera, *saved, true) && same_rotation(rotation(camera, true), *saved);
        return aimed && restored;
    }

    bool release(const Scene& scene, std::string_view reason)
    {
        if (!holder) return false;
        auto* pawn = holder->pawn.Get();
        Functions schema;
        if (!holder->held(scene) || !schema.bind() ||
            !run_stock(schema, *holder, Action::release) || !free_hands(pawn))
        {
            forget_holder(pawn, "fault", "mutation_unverified_stock_core_release");
            return false;
        }
        return forget_holder(pawn, "released", reason);
    }

    void frame_tick()
    {
        if (!available() || !holder || bracket_pawn) return;
        auto* pawn = holder->pawn.Get();
        Scene scene;
        if (!scene.bind() || !holder->same_scene(scene) || (!pawn && !holder->handle.Get()))
        {
            forget_holder(pawn, "released", "stock_core_scope_ended");
            return;
        }
        if (!holder->exact_seat(scene))
        {
            forget_holder(pawn, "fault", "stock_core_holder_scope_lost");
            return;
        }
        if (!holder->held(scene))
        {
            if (free_hands(pawn)) forget_holder(pawn, "released", "stock_core_released_by_engine");
            else forget_holder(pawn, "fault", "mutation_unverified_stock_core_holder");
            return;
        }
        std::string_view release_reason;
        if (!scene.dormant()) release_reason = "stock_core_scene_changed";
        else if (!standing(pawn) || !living_save(holder->save.Get())) release_reason = "stock_core_holder_incapacitated";
        else if (!silverfish::native_guest_regen::qualifies_detached_guest(pawn, holder->save.Get(), holder->canonical.Get()))
            release_reason = "stock_core_holder_unqualified";
        else if (Clock::now() >= holder->expires) release_reason = "stock_core_lease_expired";
        if (!release_reason.empty())
        {
            release(scene, release_reason);
            return;
        }
        if (holder->collision) return; // The accepted carrier target drives the handle.
        Functions functions;
        if (!functions.bind() || !run_stock(functions, *holder, Action::hold))
        {
            if (holder && holder->held(scene) && !release(scene, "stock_core_watchdog_release")) return;
            if (holder) forget_holder(pawn, "fault", "mutation_unverified_stock_core_hold_pose");
            else status(pawn, "fault", "mutation_unverified_stock_core_hold_pose");
            return;
        }
        if (free_hands(pawn))
        {
            forget_holder(pawn, "released", "stock_core_released_by_engine");
        }
    }

    bool guest_scene(Scene& scene, U::UObject* pawn)
    {
        return pawn && scene.bind() && actor(pawn, scene.world) && scene.dormant() && standing(pawn) &&
            role(scene.core, 1) && flag(scene.core, STR("bReplicateMovement"), true) &&
            flag(scene.capsule, STR("bGenerateOverlapEvents"), false) && live(object(scene.driver, STR("ServerConnection")));
    }

    bool frame_matches(U::FFrame* frame, U::UObject* key, U::UFunction* function)
    {
        return function && frame && frame->Object() == key && frame->Node() == function;
    }

    bool input_source(U::UFunction* event, const void* args, const U::TCHAR* event_name, const U::TCHAR* action_path)
    {
        if (!event || event != script(pawn_class, event_name) || event->GetNumParms() != 4) return false;
        auto* source = parameter<U::FObjectProperty>(event, STR("SourceAction"), 0x28);
        auto* action = find<U::UObject>(action_path);
        return live(action) && source && source->GetPropertyClass().Get() == find<U::UClass>(STR("/Script/EnhancedInput.InputAction")) &&
            object(source, args) == action;
    }

    bool mapped_input(U::UObject* pawn, U::FFrame* frame, bool pickup)
    {
        if ((pickup ? pickup_pawn : interact_pawn) == pawn) return true;
        for (int depth = 0; frame && depth < 6; ++depth)
        {
            frame = frame->PreviousFrame();
            if (!frame || frame->Object() != pawn) break;
            if (input_source(frame->Node(), frame->Locals(), pickup ? pickup_event : interact_event,
                    pickup ? pickup_action : interact_action)) return true;
        }
        return false;
    }

    bool owned_guest(U::UObject* pawn)
    {
        namespace input = silverfish::native_interaction_input;
        if (!guest.resident_world.Get()) return input::current_guest_pawn(address(pawn)) == pawn;
        return pawn && object(pawn, STR("Save")) == guest.resident_save.Get() &&
            static_cast<U::AActor*>(pawn)->GetWorld() == guest.resident_world.Get() && input::resident_loose_pickup_active(pawn);
    }

    std::optional<Rotator> stock_aim(U::UObject* pawn)
    {
        auto* camera = object(pawn, STR("Camera"));
        if (!component(camera, pawn, STR("/Script/Engine.CameraComponent"))) return {};
        auto aim = rotation(camera, false);
        if (aim)
        {
            (*aim)[0] = std::remainder((*aim)[0], 360.);
            (*aim)[1] = std::remainder((*aim)[1], 360.);
            if (std::abs((*aim)[0]) > 89.9) return {};
        }
        return aim;
    }

    std::optional<Point> eye_position(U::UObject* pawn)
    {
        auto* camera = object(pawn, STR("Camera"));
        if (!component(camera, pawn, STR("/Script/Engine.CameraComponent"))) return {};
        stock::Call call{camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, sizeof(Point)};
        auto* value = call.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(Point), true);
        if (!value || value->GetStruct().Get() != find<U::UScriptStruct>(vector_location)) return {};
        call.invoke(camera);
        Point result{};
        std::memcpy(result.data(), call.data.data(), sizeof(result));
        for (const auto axis : result)
            if (!std::isfinite(axis) || std::abs(axis) > 1e7) return {};
        return result;
    }

    Point forward(double pitch, double yaw)
    {
        const double p = pitch * std::numbers::pi / 180.;
        const double y = yaw * std::numbers::pi / 180.;
        return {std::cos(p) * std::cos(y), std::cos(p) * std::sin(y), std::sin(p)};
    }

    std::optional<double> stock_sight(const Scene& scene, U::UObject* pawn, const Rotator& look)
    {
        const auto eye = eye_position(pawn);
        auto* reach = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        if (!eye || !reach) return {};
        auto body = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
        const double offset = std::hypot((*eye)[0] - body.GetX(), (*eye)[1] - body.GetY(), (*eye)[2] - body.GetZ());
        const double limit = reach->GetPropertyValueInContainer(pawn);
        if (!std::isfinite(offset) || offset > 150. || !std::isfinite(limit) || limit <= 1. || limit > 1000.) return {};
        const auto ahead = forward(look[0], look[1]);
        const Point end{(*eye)[0] + limit * ahead[0], (*eye)[1] + limit * ahead[1], (*eye)[2] + limit * ahead[2]};
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        auto* trace = find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        if (!library || !trace || trace->GetOuterPrivate() != library->GetClassPrivate() ||
            !trace->HasAnyFunctionFlags(U::FUNC_Native) || trace->GetNumParms() != 13 || trace->GetParmsSize() > 512) return {};
        auto* context = parameter<U::FObjectProperty>(trace, STR("WorldContextObject"), 0);
        auto* start = parameter<U::FStructProperty>(trace, STR("Start"), 8);
        auto* finish = parameter<U::FStructProperty>(trace, STR("End"), 0x20);
        auto* vector = find<U::UScriptStruct>(vector_location);
        auto* channel = parameter<U::FByteProperty>(trace, STR("TraceChannel"), 0x38);
        auto* complex = parameter<U::FBoolProperty>(trace, STR("bTraceComplex"), 0x39);
        auto* ignore = field<U::FArrayProperty>(trace, STR("ActorsToIgnore"));
        auto* hit = field<U::FStructProperty>(trace, STR("OutHit"));
        auto* self = field<U::FBoolProperty>(trace, STR("bIgnoreSelf"));
        auto* found = U::CastField<U::FBoolProperty>(trace->GetReturnProperty());
        auto* hit_type = find<U::UScriptStruct>(STR("/Script/Engine.HitResult"));
        auto* contact = field<U::FWeakObjectProperty>(hit_type, STR("Component"));
        auto* impact = field<U::FStructProperty>(hit_type, STR("ImpactPoint"));
        if (!context || !start || !finish || !vector || start->GetStruct().Get() != vector || finish->GetStruct().Get() != vector ||
            start->GetSize() != sizeof(Point) || finish->GetSize() != sizeof(Point) || !channel || !complex || !ignore ||
            !hit || !hit_type || hit->GetStruct().Get() != hit_type || !self || !found || !contact || !impact ||
            impact->GetSize() != sizeof(Point) ||
            impact->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.Vector_NetQuantize"))) return {};
        struct Storage
        {
            alignas(16) std::array<std::byte, 512> data{};
            U::FArrayProperty* ignore;
            U::FStructProperty* hit;
            ~Storage()
            {
                hit->DestroyValue_InContainer(data.data());
                ignore->DestroyValue_InContainer(data.data());
            }
        } args{{}, ignore, hit};
        auto* data = args.data.data();
        ignore->InitializeValue_InContainer(data);
        hit->InitializeValue_InContainer(data);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), pawn);
        std::memcpy(start->ContainerPtrToValuePtr<void>(data), eye->data(), sizeof(Point));
        std::memcpy(finish->ContainerPtrToValuePtr<void>(data), end.data(), sizeof(Point));
        channel->SetPropertyValueInContainer(data, 1); // Complex stock Visibility trace used by LookTrace.
        complex->SetPropertyValueInContainer(data, true);
        self->SetPropertyValueInContainer(data, true);
        library->ProcessEvent(trace, data);
        if (!found->GetPropertyValueInContainer(data)) return {};
        const auto* output = hit->ContainerPtrToValuePtr<void>(data);
        const auto* part = contact->GetPropertyValueInContainer(output).Get();
        if (!part || part->GetOuterPrivate() != scene.core) return {};
        Point point{};
        std::memcpy(point.data(), impact->ContainerPtrToValuePtr<void>(output), sizeof(point));
        const auto distance = std::hypot((*eye)[0] - point[0], (*eye)[1] - point[1], (*eye)[2] - point[2]);
        return std::isfinite(distance) && distance > 1. && distance < limit ? std::optional{distance} : std::nullopt;
    }

    void local_input(Iteration& call, U::UObject* pawn, const Functions& functions, const void* args, U::FFrame* frame)
    {
        if (!args || (!frame && !guest.resident_world.Get()) || !guest.pawn.Get() || guest.pawn.Get() != pawn ||
            Clock::now() >= guest.expires ||
            functions.throwing->GetPropertyValueInContainer(args) || functions.dropping->GetPropertyValueInContainer(args) ||
            !owned_guest(pawn)) return;
        Scene scene;
        if (!guest_scene(scene, pawn) || scene.core != guest.core.Get() || !free_hands(pawn) ||
            (!guest.holder && !focus(pawn, scene.core))) return;
        const bool pickup = functions.pickup->GetPropertyValueInContainer(args);
        const bool native_input = guest.resident_world.Get() != nullptr;
        if (pickup || native_input)
        {
            if (!mapped_input(pawn, frame, pickup)) return;
        }
        else if (!silverfish::native_interaction_input::consume_current_press(pawn)) return;
        const auto aim = native_input && !guest.holder ? stock_aim(pawn) : std::optional{Rotator{}};
        if (!aim) return;
        call.PreventOriginalFunctionCall();
        if (call.OriginalFunctionCallPrevented() && !guest.pending && sequence < max_serial)
        {
            guest.pending = ++sequence;
            guest.input = pickup ? Input::pickup : Input::interact;
            guest.intent = guest.holder ? Action::release : Action::grab;
            guest.aim = *aim;
        }
    }

    void capsule_overlap(Iteration& call, U::UObject* value, U::UFunction* function, const void* args)
    {
        if (args && exact(value, cradle_class) && function == script(cradle_class, overlap_event) &&
            function->GetNumParms() == 6 &&
            silverfish::native_mindcore::guard_resident_guest_overlap(static_cast<U::AActor*>(value)->GetWorld(), value,
                object(parameter<U::FObjectProperty>(function, STR("OverlappedComponent"), 0), args),
                object(parameter<U::FObjectProperty>(function, STR("OtherActor"), 8), args)))
        {
            call.PreventOriginalFunctionCall();
            return;
        }
        // Only an exact, already managed Core can authorize the stock Player0 protection.
        if (!args || (!holder && !managed_core.Get())) return;
        Scene scene;
        if (!scene.bind() || !scene.authority() || !scene.dormant() || scene.cradle != value ||
            !flag(scene.capsule, STR("bGenerateOverlapEvents"), true) ||
            function != script(cradle_class, overlap_event) || function->GetNumParms() != 6 ||
            object(parameter<U::FObjectProperty>(function, STR("OverlappedComponent"), 0), args) != scene.capsule ||
            object(parameter<U::FObjectProperty>(function, STR("OtherActor"), 8), args) != scene.core) return;
        auto* other = object(parameter<U::FObjectProperty>(function, STR("OtherComp"), 16), args);
        if (!component(other, scene.core, STR("/Script/Engine.StaticMeshComponent"))) return;
        if (inside_overlap)
        {
            call.PreventOriginalFunctionCall();
            return;
        }
        if (holder && holder->same_scene(scene))
        {
            inside_overlap = true;
            const bool released = release(scene, "stock_core_capsule_release");
            inside_overlap = false;
            if (!released)
            {
                call.PreventOriginalFunctionCall();
                return;
            }
        }
        if (managed_core.Get() != scene.core) return;
        auto* host = host_pawn(scene);
        auto* unrelated = object(host, STR("HeldObject"));
        if (live(unrelated) && unrelated != scene.core)
        {
            guarded_host = host;
            guarded_cradle = scene.cradle;
            mount_fence = Clock::now() + timeout;
        }
    }

    bool carried_core_self_contact(U::UObject* pawn, U::UFunction* function, const void* args)
    {
        if (!holder || !holder->collision || !args || pawn != holder->pawn.Get() ||
            function != script(pawn_class, STR("ReceiveHit")) || function->GetNumParms() != 8 ||
            function->GetReturnProperty()) return false;
        Scene scene;
        if (!scene.bind() || !scene.dormant() || !holder->held(scene)) return false;
        auto* own = object(parameter<U::FObjectProperty>(function, STR("MyComp"), 0), args);
        auto* other = object(parameter<U::FObjectProperty>(function, STR("Other"), 8), args);
        auto* part = object(parameter<U::FObjectProperty>(function, STR("OtherComp"), 0x10), args);
        auto* normal = parameter<U::FStructProperty>(function, STR("HitNormal"), 0x38);
        const bool core_part = part == scene.mesh || (component(part, scene.core, STR("/Script/Engine.StaticMeshComponent")) &&
            part->GetFName() == U::FName{STR("SM_MindCoffin_Body"), U::FNAME_Find});
        if (!component(own, pawn, STR("/Script/Engine.CapsuleComponent")) || own != object(pawn, STR("RootComponent")) ||
            other != scene.core || !core_part || !normal || normal->GetSize() != sizeof(Point) ||
            normal->GetStruct().Get() != find<U::UScriptStruct>(vector_location)) return false;
        Point direction{};
        std::memcpy(direction.data(), normal->ContainerPtrToValuePtr<void>(args), sizeof(direction));
        return std::isfinite(direction[2]) && direction[2] > 0.0;
    }

    void intercept(Iteration& call, U::UObject* value, U::UFunction* function, const void* args, U::FFrame* frame)
    {
        if (!available() || !function || !value || call.OriginalFunctionCallPrevented()) return;
        const auto name = function->GetFName();
        if (holder && trace_enabled() && value == holder->handle.Get() &&
            name == U::FName{STR("ReleaseComponent"), U::FNAME_Find} &&
            function == find<U::UFunction>(STR("/Script/Engine.PhysicsHandleComponent:ReleaseComponent")))
            trace_release(*holder, "handle_release", bracket_pawn ? "mod_dispatch" : "stock_call", frame);
        if (name == pickup_name && !frame && guest.pawn.Get() == value &&
            Clock::now() < guest.expires && input_source(function, args, pickup_event, pickup_action))
        {
            pickup_pawn = value;
            return;
        }
        if (name == interact_name && !frame && guest.resident_world.Get() && guest.pawn.Get() == value && Clock::now() < guest.expires &&
            function == script(pawn_class, interact_event) && input_source(function, args, interact_event, interact_action))
        {
            interact_pawn = value;
            return;
        }
        if (name == overlap_name)
        {
            capsule_overlap(call, value, function, args);
            return;
        }
        if (name == hit_name)
        {
            // Stock ReceiveHit drops a prop when the carrier lands on it. A guest-driven
            // Core can trigger that branch when it brushes its own carrier's capsule.
            if (carried_core_self_contact(value, function, args))
            {
                call.PreventOriginalFunctionCall();
                trace_release(*holder, "core_self_contact", "ignored", frame);
            }
            return;
        }
        if (name != grab_name && name != hold_name && name != stats_name) return;
        if (name == stats_name)
        {
            if (value == bracket_pawn && function == script(pawn_class, STR("ApplyDynamicStats")) && no_args(function))
                call.PreventOriginalFunctionCall();
            return;
        }
        if (value == bracket_pawn) return;
        const bool managed_holder = holder && value == holder->pawn.Get();
        const bool guest_input = guest.pawn.Get() == value && Clock::now() < guest.expires;
        const bool mount_host = guarded_host.Get() == value && Clock::now() < mount_fence;
        if (!holder && !guest_input && !mount_host) return;
        Functions functions;
        if (!functions.bind()) return;
        if (function == functions.hold && managed_holder)
        {
            Scene scene;
            if (scene.bind() && holder->held(scene)) call.PreventOriginalFunctionCall();
            return;
        }
        if (function != functions.grab || !args) return;
        if (managed_holder && trace_enabled())
        {
            if (functions.dropping->GetPropertyValueInContainer(args))
                trace_release(*holder, "stock_grab_release", "drop", frame);
            else if (functions.throwing->GetPropertyValueInContainer(args))
                trace_release(*holder, "stock_grab_release", "throw", frame);
        }
        if (mount_host && functions.dropping->GetPropertyValueInContainer(args) &&
            !functions.throwing->GetPropertyValueInContainer(args) &&
            !functions.pickup->GetPropertyValueInContainer(args))
        {
            auto* ancestry = frame ? frame->PreviousFrame() : nullptr;
            auto* graph = script(cradle_class, STR("ExecuteUbergraph_MindCore_Cradle_BP"));
            auto* cradle = guarded_cradle.Get();
            if (frame_matches(ancestry, cradle, graph))
            {
                Scene scene;
                auto* prop = object(value, STR("HeldObject"));
                if (scene.bind() && scene.authority() && scene.cradle == cradle && host_pawn(scene) == value &&
                    live(prop) && prop != scene.core)
                {
                    call.PreventOriginalFunctionCall();
                    return;
                }
            }
        }
        if (guest_input)
        {
            local_input(call, value, functions, args, frame);
            return;
        }
        // Native stock Grab does not itself exclude a second grab of the same live component.
        if (holder && !managed_holder && !functions.throwing->GetPropertyValueInContainer(args) &&
            !functions.dropping->GetPropertyValueInContainer(args) && focus(value, holder->core.Get()))
        {
            Scene scene;
            if (scene.bind() && holder->held(scene) && host_pawn(scene) == value && free_hands(value))
                call.PreventOriginalFunctionCall();
        }
    }

    void clear_guest() { guest = {}; }

    int set_guest(const Lua& lua)
    {
        const auto report = [&](bool ok) { lua.set_bool(ok); return 1; };
        if (!available() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_bool(2)) return report(false);
        const auto requested = lua.get_integer();
        const bool owns = lua.get_bool();
        auto* pawn = requested > 0 ? silverfish::native_interaction_input::current_guest_pawn(static_cast<Address>(requested)) : nullptr;
        Scene scene;
        if (!guest_scene(scene, pawn))
        {
            clear_guest();
            return report(false);
        }
        const auto now = Clock::now();
        if (guest.pawn.Get() != pawn || guest.core.Get() != scene.core || now >= guest.expires) clear_guest();
        guest.pawn = pawn;
        guest.core = scene.core;
        guest.expires = now + timeout;
        guest.holder = owns;
        return report(true);
    }

    int take_guest(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() != 1 || !lua.is_integer(1) || !guest.pending ||
            Clock::now() >= guest.expires) return 0;
        const auto requested = lua.get_integer();
        auto* pawn = guest.pawn.Get();
        Scene scene;
        if (requested <= 0 || static_cast<Address>(requested) != address(pawn) ||
            silverfish::native_interaction_input::current_guest_pawn(address(pawn)) != pawn ||
            !guest_scene(scene, pawn) || scene.core != guest.core.Get()) return 0;
        lua.set_integer(static_cast<std::int64_t>(guest.pending));
        lua.set_string(guest.intent == Action::grab ? "grab" : "release");
        lua.set_string(guest.input == Input::interact ? "interact" : "pickup");
        guest.pending = 0;
        return 3;
    }

    native::CarryResult run_carry(const Scene& scene, U::UObject* pawn, U::UObject* detached, U::UObject* canonical,
        Action action, const Rotator& look, const std::optional<Point>& target)
    {
        const auto report = [](bool ok, std::string_view reason) { return native::CarryResult{ok, latest_state, reason}; };
        if (action == Action::release)
        {
            if (!holder || !holder->same_scene(scene) || holder->pawn.Get() != pawn || holder->save.Get() != detached ||
                holder->canonical.Get() != canonical) return report(false, "stock_core_carry_owner");
            const bool released = release(scene, "stock_core_released");
            return report(released, released ? "stock_core_released" : latest_reason);
        }
        if (!scene.dormant() || !flag(scene.core, STR("bReplicates"), true) || !flag(scene.core, STR("bReplicateMovement"), true))
            return report(false, "stock_core_carry_not_dormant_or_replicating");
        if (!standing(pawn) || !living_save(detached) ||
            !silverfish::native_guest_regen::qualifies_detached_guest(pawn, detached, canonical))
            return report(false, "stock_core_carry_owner");
        if (action == Action::hold)
        {
            if (!holder || holder->pawn.Get() != pawn || !holder->held(scene)) return report(false, "stock_core_carry_owner");
            if (target && !carrier_target_in_range(pawn, *target))
            {
                release(scene, "stock_core_carrier_target_out_of_range");
                return report(false, latest_reason);
            }
            if (target)
            {
                if (!enable_carrier_collision(scene) || !holder || !holder->held(scene) ||
                    !set_carrier_target(holder->handle.Get(), *target, look[1]))
                {
                    if (holder && free_hands(pawn)) forget_holder(pawn, "released", "stock_core_released_by_engine");
                    else if (holder) release(scene, "stock_core_carrier_target_unavailable");
                    return report(false, latest_reason);
                }
                if (!holder || !holder->held(scene)) return report(false, latest_reason);
            }
            else if (holder->collision)
            {
                release(scene, "stock_core_carrier_target_missing");
                return report(false, latest_reason);
            }
            holder->look = look;
            holder->expires = Clock::now() + authority_timeout;
            status(pawn, "held", "stock_core_renewed");
            return report(true, "stock_core_renewed");
        }
        auto* host = host_pawn(scene);
        auto* host_handle = object(host, STR("PhysicsHandle"));
        if (holder || !host || !component(host_handle, host, handle_class))
            return report(false, "stock_core_carry_grab_unqualified");
        const auto host_held = grabbed(host_handle);
        const silverfish::stock_wallet::Wallet flags;
        if (!host_held || *host_held == scene.mesh || object(host, STR("HeldObject")) == scene.core ||
            !focus(pawn, scene.core) || !free_hands(pawn) || !flags.bind(scene.game) ||
            flags.flag_value(scene.game, STR("MC_007_Console")).first != 0)
            return report(false, "stock_core_carry_grab_unqualified");
        Holder next{pawn, detached, canonical, scene.core, scene.cradle, object(pawn, STR("PhysicsHandle")),
            object(pawn, STR("Camera")), Clock::now() + authority_timeout, look};
        Functions functions;
        if (!next.exact_seat(scene) || !functions.bind()) return report(false, "stock_core_carry_schema");
        const bool invoked = run_stock(functions, next, Action::grab);
        if (!next.held(scene))
        {
            if (free_hands(pawn)) return report(false, invoked ? "stock_core_grab_refused" : "stock_core_carry_pose");
            status(pawn, "fault", "mutation_unverified_stock_core_grab");
            return report(false, latest_reason);
        }
        holder = next;
        managed_core = scene.core;
        if (!invoked)
        {
            release(scene, "stock_core_watchdog_release");
            status(pawn, "fault", "mutation_unverified_stock_core_grab_pose");
            return report(false, latest_reason);
        }
        status(pawn, "held", "stock_core_grabbed");
        return report(true, "stock_core_grabbed");
    }

    int run_authority(const Lua& lua)
    {
        const auto report = [&](bool ok, std::string_view reason) { lua.set_bool(ok); lua.set_string(reason); return 2; };
        const int count = lua.get_stack_size();
        const bool posed = count == 11;
        if (!available() || bracket_pawn || (count != 8 && !posed) || !lua.is_string(6) ||
            !lua.is_number(7) || !lua.is_number(8) ||
            (posed && (!lua.is_number(9) || !lua.is_number(10) || !lua.is_number(11))))
            return report(false, "stock_core_carry_arguments");
        std::array<Address, 5> addresses{};
        for (auto& value : addresses)
        {
            if (!lua.is_integer(1)) return report(false, "stock_core_carry_arguments");
            const auto integer = lua.get_integer();
            if (integer <= 0) return report(false, "stock_core_carry_arguments");
            value = static_cast<Address>(integer);
        }
        const auto verb = lua.get_string();
        const auto pitch = lua.get_number();
        const auto yaw = lua.get_number();
        if ((verb != "grab" && verb != "hold" && verb != "release") || (posed && verb != "hold") ||
            !std::isfinite(pitch) || std::abs(pitch) > 89.9 || !std::isfinite(yaw) || std::abs(yaw) > 180)
            return report(false, "stock_core_carry_arguments");
        Point target{};
        if (posed)
        {
            for (auto& axis : target)
            {
                axis = lua.get_number();
                if (!std::isfinite(axis) || std::abs(axis) > 10000000)
                    return report(false, "stock_core_carry_arguments");
            }
        }
        Scene scene;
        if (!scene.bind() || !scene.authority() || address(scene.core) != addresses[3] || address(scene.cradle) != addresses[4])
            return report(false, "stock_core_carry_scene");
        U::UObject* pawn{};
        if (holder && address(holder->pawn.Get()) == addresses[0]) pawn = holder->pawn.Get();
        else if (!holder && verb == "grab")
        {
            U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
                if (address(candidate) != addresses[0]) return RC::LoopAction::Continue;
                pawn = candidate;
                return RC::LoopAction::Break;
            });
        }
        auto* detached = object(pawn, STR("Save"));
        auto* canonical = object(scene.game, STR("SaveSlot_Ref"));
        if (!pawn || address(detached) != addresses[1] || address(canonical) != addresses[2])
            return report(false, "stock_core_carry_owner");
        const auto action = verb == "grab" ? Action::grab : verb == "hold" ? Action::hold : Action::release;
        const auto result = run_carry(scene, pawn, detached, canonical, action, {pitch, yaw, 0.},
            posed ? std::optional{target} : std::nullopt);
        return report(result.accepted, result.reason);
    }

    int read_authority(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() != 0) return 0;
        lua.set_string(latest_state);
        lua.set_string(latest_reason);
        lua.set_integer(static_cast<std::int64_t>(receipt_pawn));
        return 3;
    }
}

namespace silverfish::native_mindcore_carry
{
    bool observe_resident_guest(const Seat& seat, bool owns_core)
    {
        namespace mindcore = silverfish::native_mindcore;
        if (!available() || !mindcore::observe_resident_guest(seat))
        {
            clear_resident_guest();
            return false;
        }
        Scene current;
        if (!guest_scene(current, seat.pawn) || current.world != seat.world)
        {
            clear_resident_guest();
            return false;
        }
        const auto now = Clock::now();
        if (guest.resident_world.Get() != seat.world || guest.resident_save.Get() != seat.save ||
            guest.pawn.Get() != seat.pawn || guest.core.Get() != current.core || now >= guest.expires)
            guest = {};
        guest.resident_world = seat.world;
        guest.resident_save = seat.save;
        guest.pawn = seat.pawn;
        guest.core = current.core;
        guest.expires = now + timeout;
        guest.holder = owns_core;
        return true;
    }

    std::optional<GuestEdge> peek_resident_input(U::UWorld* world)
    {
        if (!available() || !world || guest.resident_world.Get() != world || !guest.pending ||
            Clock::now() >= guest.expires || !owned_guest(guest.pawn.Get())) return {};
        return GuestEdge{guest.pending, guest.intent == Action::grab, guest.input == Input::pickup,
            guest.aim[0], guest.aim[1]};
    }

    bool consume_resident_input(U::UWorld* world, std::uint64_t serial)
    {
        const auto current = peek_resident_input(world);
        if (!current || current->sequence != serial) return false;
        guest.pending = 0;
        return true;
    }

    std::optional<GuestAim> resident_aim(U::UWorld* world)
    {
        auto* pawn = guest.pawn.Get();
        if (!available() || !world || guest.resident_world.Get() != world || !guest.holder ||
            Clock::now() >= guest.expires || !owned_guest(pawn)) return {};
        const auto aim = stock_aim(pawn);
        const auto eye = eye_position(pawn);
        if (!aim || !eye) return {};
        const auto look = forward((*aim)[0], (*aim)[1]);
        auto body = static_cast<U::AActor*>(pawn)->K2_GetActorRotation();
        const auto horizontal = look[2] > 0. ? look : forward(body.GetPitch(), body.GetYaw());
        constexpr double stock_hold_distance = 110.;
        const Point grip{(*eye)[0] + stock_hold_distance * horizontal[0],
            (*eye)[1] + stock_hold_distance * horizontal[1], (*eye)[2] + stock_hold_distance * look[2]};
        for (const auto axis : grip) if (!std::isfinite(axis) || std::abs(axis) > 1e7) return {};
        return GuestAim{(*aim)[0], (*aim)[1], grip};
    }

    void clear_resident_guest()
    {
        if (!U::IsInGameThreadRaw() || !guest.resident_world.Get()) return;
        pickup_pawn = interact_pawn = nullptr;
        guest = {};
    }

    CarryResult resident_authority(const Seat& seat, U::UObject* pawn, U::UObject* detached,
        std::string_view lease, std::uint64_t serial, Edge edge, double pitch, double yaw,
        const std::optional<Point>& grip)
    {
        const auto refused = [](std::string_view reason) { return CarryResult{false, "refused", reason}; };
        if (!available() || bracket_pawn || lease.size() != 32 || lease.find_first_not_of("0123456789abcdef") != lease.npos ||
            lease.find_first_not_of('0') == lease.npos || !serial || serial > max_serial ||
            !native_stock_door::qualified_guest(seat, pawn, detached) ||
            !std::isfinite(pitch) || std::abs(pitch) > 89.9 || !std::isfinite(yaw) || std::abs(yaw) > 180. ||
            ((edge == Edge::hold) != grip.has_value())) return refused("stock_core_carry_arguments");
        Scene scene;
        if (!scene.bind() || scene.world != seat.world || !scene.authority() || host_pawn(scene) != seat.pawn)
            return refused("stock_core_carry_scene");
        if (resident.world.Get() != seat.world) resident = {};
        const Rotator look{pitch, yaw, 0.};
        if (edge != Edge::grab)
        {
            if (lease != resident.lease || serial <= resident.sequence || resident.pawn.Get() != pawn ||
                resident.save.Get() != detached || receipt_pawn != address(pawn))
                return refused("stock_core_carry_owner");
            if (!holder && edge == Edge::release && latest_state == "released")
            {
                resident.sequence = serial;
                return {true, latest_state, latest_reason};
            }
            const auto result = run_carry(scene, pawn, detached, seat.save, edge == Edge::hold ? Action::hold : Action::release,
                look, grip);
            if (result.accepted)
            {
                resident.sequence = serial;
                resident.look = look;
            }
            return result;
        }
        if (holder || lease == resident.lease || !free_hands(pawn) || object(pawn, STR("InteractionTarget_Component")))
            return refused("stock_core_carry_grab_unqualified");
        auto* looked_at = field<U::FObjectProperty>(pawn, STR("ActorBeingLookedAt"));
        auto* range = field<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        const auto hit = stock_sight(scene, pawn, look);
        if (!looked_at || !range || !hit) return refused("stock_core_not_first_visible_hit");
        const auto before = range->GetPropertyValueInContainer(pawn);
        if (!std::isfinite(before)) return refused("stock_core_focus_unavailable");
        U::FWeakObjectPtr previous{object(looked_at, pawn)}, owner{pawn};
        const auto write_focus = [&](U::UObject* actor, double distance) {
            looked_at->SetObjectPropertyValue(looked_at->ContainerPtrToValuePtr<void>(pawn), actor);
            range->SetPropertyValueInContainer(pawn, distance);
        };
        write_focus(scene.core, *hit);
        const auto result = run_carry(scene, pawn, detached, seat.save, Action::grab, look, {});
        if (owner.Get() != pawn) return refused("stock_core_focus_owner_changed");
        write_focus(previous.Get(), before);
        if (result.accepted || result.state == "fault")
            resident = {seat.world, pawn, detached, std::string{lease}, serial, look};
        return result;
    }

    std::string resident_authority_row(const Seat& seat)
    {
        if (!available() || !seat.world || resident.world.Get() != seat.world || !resident.sequence) return {};
        auto* pawn = resident.pawn.Get();
        if (!pawn || address(pawn) != receipt_pawn || !native_stock_door::qualified_guest(seat, pawn, resident.save.Get()))
            return {};
        const auto state = latest_state == "fault" ? "failure" :
            latest_state == "released" && latest_reason == "stock_core_capsule_release" ? "mount_released" : latest_state;
        if (state != "held" && state != "released" && state != "mount_released" && state != "failure") return {};
        return std::format("native-mindcore-authority-carry\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.3f}\t{:.3f}\n",
            native_mindcore::map, actor_name, RC::to_utf8_string(pawn->GetFullName()), resident.lease, state,
            resident.sequence, latest_reason, resident.look[0], resident.look[1]);
    }

    void install_hooks()
    {
        if (!enabled() || installed.load(std::memory_order_acquire)) return;
        grab_name = U::FName{STR("Grab_Release_Object"), U::FNAME_Add};
        hold_name = U::FName{STR("HoldObject"), U::FNAME_Add};
        stats_name = U::FName{STR("ApplyDynamicStats"), U::FNAME_Add};
        overlap_name = U::FName{overlap_event, U::FNAME_Add};
        pickup_name = U::FName{pickup_event, U::FNAME_Add};
        interact_name = U::FName{interact_event, U::FNAME_Add};
        hit_name = U::FName{STR("ReceiveHit"), U::FNAME_Add};
        hooks[0] = Hooks::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* object, U::UFunction* function, void* args) {
                intercept(call, object, function, args, nullptr);
            }, {false, false, owner, STR("Fence one stock MindCore carry callback")});
        hooks[1] = Hooks::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& call, U::UObject* object, U::FFrame& frame, void*) {
                if (frame.Object() == object) intercept(call, object, frame.Node(), frame.Locals(), &frame);
            }, {false, false, owner, STR("Route mapped stock MindCore carry")});
        hooks[2] = Hooks::RegisterEngineTickPreCallback(
            [](Iteration&, U::UEngine*, float, bool) { frame_tick(); },
            {false, false, owner, STR("Maintain verified guest MindCore physics handle")});
        hooks[3] = Hooks::RegisterProcessEventPostCallback(
            [](Iteration&, U::UObject* object, U::UFunction* function, void*) {
                if (available() && pickup_pawn == object && function && function->GetFName() == pickup_name)
                    pickup_pawn = nullptr;
                if (available() && interact_pawn == object && function && function->GetFName() == interact_name)
                    interact_pawn = nullptr;
            }, {false, false, owner, STR("Clear exact mapped MindCore pickup context")});
        for (const auto hook : hooks)
        {
            if (hook != Hooks::ERROR_ID) continue;
            uninstall_hooks();
            return;
        }
        installed.store(true, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        if (available() && holder)
        {
            auto* pawn = holder->pawn.Get();
            Scene scene;
            if (scene.bind() && holder->held(scene)) release(scene, "stock_core_scope_ended");
            else forget_holder(pawn, "released", "stock_core_scope_ended");
        }
        installed.store(false, std::memory_order_release);
        for (auto& hook : hooks)
        {
            if (hook != Hooks::ERROR_ID) Hooks::UnregisterCallback(hook);
            hook = Hooks::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        if (!enabled()) return;
        lua.register_function("SilverfishSetNativeMindCoreCarryInputScope", set_guest);
        lua.register_function("SilverfishTakeNativeMindCoreCarryInput", take_guest);
        lua.register_function("SilverfishClearNativeMindCoreCarryInputScope", [](const Lua&) {
            if (available()) clear_guest();
            return 0;
        });
        lua.register_function("SilverfishRunNativeMindCoreCarry", run_authority);
        lua.register_function("SilverfishReadNativeMindCoreCarry", read_authority);
    }
}
