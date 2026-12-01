#include "guest_reload_input.hpp"
#include "guest_item.hpp"
#include "guest_join.hpp"
#include "guest_primary_input.hpp"
#include "local_bridge.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <string>
#include <utility>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    namespace reload = silverfish::native_guest_reload_input;
    namespace items = silverfish::native_guest_item;
    namespace weapons = silverfish::native_guest_primary_input;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using silverfish::weather_reflection::find;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto environment = "SILVERFISH_COOP_NATIVE_GUEST_RELOAD_INPUT";
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto input_path = STR("/Game/Classes/Player/Player_Inputs/IA_Reload.IA_Reload");
    constexpr auto selector_path = STR("/Game/Classes/GUI/New/AmmoTypeSelect.AmmoTypeSelect_C");
    constexpr auto ammo_path = STR("/Game/Classes/Items/Ammo_Master_BP.Ammo_Master_BP_C");
    constexpr std::array event_paths{
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Reload_K2Node_EnhancedInputActionEvent_31"),
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Reload_K2Node_EnhancedInputActionEvent_30"),
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Reload_K2Node_EnhancedInputActionEvent_32"),
    };
    constexpr auto press_timeout = std::chrono::seconds(2);
    constexpr auto intent_timeout = std::chrono::seconds(3);
    constexpr auto result_timeout = std::chrono::seconds(6);
    constexpr std::uint64_t max_sequence = (std::uint64_t{1} << 53) - 1;

    template <typename T>
    T* field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* prop = object ? Unreal::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return prop && prop->GetArrayDim() == 1 ? prop : nullptr;
    }

    template <typename T>
    T* input(Unreal::UFunction* function, const Unreal::TCHAR* name, int offset)
    {
        auto* property = field<T>(function, name);
        return property && property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
            !property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm | Unreal::CPF_OutParm) &&
            property->GetOffset_Internal() == offset && offset + property->GetSize() <= function->GetParmsSize()
            ? property : nullptr;
    }

    Unreal::UObject* object_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = field<Unreal::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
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

    bool enabled() { return env_flag(environment); }

    bool fixture_enabled()
    {
        return enabled() && env_flag("SILVERFISH_COOP_HEADLESS") &&
            env_flag("SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES");
    }

    struct InputEvent
    {
        Unreal::FWeakObjectPtr function{};
        Unreal::FStructProperty* value{};
        Unreal::FFloatProperty* elapsed{};
        Unreal::FFloatProperty* triggered{};
        Unreal::FObjectProperty* source{};
    };

    struct Schema
    {
        Unreal::FWeakObjectPtr pawn{};
        Unreal::FWeakObjectPtr controller{};
        Unreal::FWeakObjectPtr local_player{};
        Unreal::FWeakObjectPtr connection{};
        Unreal::FWeakObjectPtr input{};
        std::array<InputEvent, 3> events{};
    };

    Schema schema;
    Clock::time_point next_lookup{};
    std::array callbacks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};
    std::atomic<bool> installed{};
    std::atomic<bool> lua_owner{};

    struct ReloadWeapon
    {
        Unreal::FWeakObjectPtr receiver{};
        std::string guid;
        bool underbarrel{};

        bool matches(const ReloadWeapon& other) const
        {
            return receiver.Get() && receiver.Get() == other.receiver.Get() &&
                guid == other.guid && underbarrel == other.underbarrel;
        }
    };

    ReloadWeapon reload_weapon(Unreal::UObject* pawn)
    {
        auto* receiver = object_field(pawn, STR("EquipedItem"));
        auto guid = silverfish::native_guest_item::local_equipped_identity(pawn, receiver);
        if (guid.empty()) return {};
        const auto* intercept = object_field(receiver, STR("InputIntercept"));
        const bool loki = intercept && silverfish::native_guest_item::active_loki_barrel(pawn, receiver) == intercept;
        if (intercept && !loki) return {};
        return {Unreal::FWeakObjectPtr{receiver}, std::move(guid), loki};
    }

    struct Input
    {
        Unreal::FWeakObjectPtr pawn{};
        Clock::time_point expires{};
        ReloadWeapon weapon;
        std::string ammo;
        bool runs_locally{};
    };

    Input press;
    Input pending;
    std::uint64_t sequence{};

    struct LocalResult
    {
        Unreal::FWeakObjectPtr pawn;
        Clock::time_point expires;
        std::string unsent;
    };
    thread_local LocalResult local_result;

    void clear_local_result()
    {
        local_result = {};
        items::clear_local_reload();
    }

    void cancel_press()
    {
        if (press.runs_locally) items::clear_local_reload();
        press = {};
    }

    struct OrdinaryScope
    {
        Unreal::FWeakObjectPtr pawn, controller, world, driver, connection, save;
        std::string session, visit, map, scope, name;
    };
    OrdinaryScope ordinary;

    bool ordinary_matches(Unreal::UObject* pawn)
    {
        if (!pawn || ordinary.pawn.Get() != pawn || !ordinary.save.Get() || ordinary.scope.empty()) return false;
        auto* world = static_cast<Unreal::UWorld*>(ordinary.world.Get());
        auto* driver = ordinary.driver.Get();
        return static_cast<Unreal::AActor*>(pawn)->GetWorld() == world &&
            object_field(pawn, STR("Controller")) == ordinary.controller.Get() &&
            object_field(world, STR("NetDriver")) == driver &&
            object_field(driver, STR("ServerConnection")) == ordinary.connection.Get() &&
            object_field(pawn, STR("Save")) == ordinary.save.Get() &&
            object_field(object_field(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) == ordinary.save.Get() &&
            silverfish::native_guest_join::ordinary_visit_matches(world, ordinary.session, ordinary.visit, ordinary.map, ordinary.scope);
    }

    void publish_intent(Unreal::UObject* pawn)
    {
        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        if (!live(world)) return;
        auto area = RC::to_utf8_string(world->GetPathName());
        const auto separator = area.find('.');
        if (!area.starts_with("/Game/Classes/Maps/") || separator == std::string::npos) return;
        area.resize(separator);
        const auto captured = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::string record = "native-guest-reload-intent\t" + area + '\t' + RC::to_utf8_string(pawn->GetFullName()) +
            '\t' + std::to_string(sequence) + '\t' + pending.weapon.guid +
            (pending.weapon.underbarrel ? "\tloki" : "\tprimary");
        if (!pending.ammo.empty()) record += '\t' + pending.ammo;
        record += '\t' + std::to_string(captured) + '\n';
        // Keep the pending status row available if the bridge is absent or busy.
        silverfish::local_bridge::queue_input(std::move(record));
    }

    void bind_schema()
    {
        auto* pawn = find<Unreal::UClass>(pawn_path);
        if (!pawn) return;
        schema.pawn = pawn;
        schema.controller = find<Unreal::UClass>(controller_path);
        schema.local_player = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
        schema.connection = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        schema.input = find<Unreal::UObject>(input_path);
        auto* action_type = find<Unreal::UClass>(STR("/Script/EnhancedInput.InputAction"));
        auto* value_type = find<Unreal::UScriptStruct>(STR("/Script/EnhancedInput.InputActionValue"));
        for (std::size_t index = 0; index < event_paths.size(); ++index)
        {
            auto* function = find<Unreal::UFunction>(event_paths[index]);
            if (!function || function->GetOuterPrivate() != pawn) continue;
            auto& event = schema.events[index];
            event.function = function;
            if (function->GetNumParms() != 4 || function->GetParmsSize() != 0x30 || function->GetReturnProperty() ||
                function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) continue;
            auto* value = input<Unreal::FStructProperty>(function, STR("ActionValue"), 0);
            auto* source = input<Unreal::FObjectProperty>(function, STR("SourceAction"), 0x28);
            if (!value || !value_type || value->GetStruct().Get() != value_type || value->GetSize() != 0x20 ||
                !action_type || !source || source->GetPropertyClass().Get() != action_type) continue;
            event.value = value;
            event.elapsed = input<Unreal::FFloatProperty>(function, STR("ElapsedTime"), 0x20);
            event.triggered = input<Unreal::FFloatProperty>(function, STR("TriggeredTime"), 0x24);
            event.source = source;
        }
    }

    // Scope the guard to the physically local client player. A listen host's
    // stock reload remains untouched, even if the feature environment leaks.
    bool local_client(Unreal::UObject* pawn)
    {
        if (!live(pawn) || pawn->GetClassPrivate() != schema.pawn.Get()) return false;
        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        auto* controller = object_field(pawn, STR("Controller"));
        auto* player = object_field(controller, STR("Player"));
        auto* driver = object_field(world, STR("NetDriver"));
        auto* server = object_field(driver, STR("ServerConnection"));
        auto* local_type = Unreal::Cast<Unreal::UClass>(schema.local_player.Get());
        auto* connection_type = Unreal::Cast<Unreal::UClass>(schema.connection.Get());
        return live(world) && live(controller) && controller->GetClassPrivate() == schema.controller.Get() &&
            object_field(controller, STR("Pawn")) == pawn && static_cast<Unreal::AActor*>(controller)->GetWorld() == world &&
            live(player) && local_type && player->IsA(local_type) && object_field(player, STR("PlayerController")) == controller &&
            live(driver) && object_field(driver, STR("World")) == world && live(server) && connection_type &&
            server->IsA(connection_type) && object_field(server, STR("Driver")) == driver;
    }

    bool standing_autonomous(Unreal::UObject* pawn)
    {
        auto* role = field<Unreal::FByteProperty>(pawn, STR("Role"));
        auto* dead = field<Unreal::FBoolProperty>(pawn, STR("Dead"));
        return role && role->GetPropertyValueInContainer(pawn) == 2 && dead && !dead->GetPropertyValueInContainer(pawn);
    }

    bool owns_reload(Unreal::UObject* pawn)
    {
        return local_client(pawn) && (lua_owner.load(std::memory_order_acquire) || ordinary_matches(pawn));
    }

    bool ordinary_can_begin_reload(Unreal::UObject* pawn)
    {
        if (ordinary.pawn.Get() != pawn) return true;
        constexpr std::array flags{STR("IsWeaponBlocked"), STR("UsingItem"), STR("Reloading"), STR("HeadUnderWater")};
        return std::ranges::all_of(flags, [pawn](const auto* name) {
            auto* property = field<Unreal::FBoolProperty>(pawn, name);
            return property && !property->GetPropertyValueInContainer(pawn);
        });
    }

    void close_selector(Unreal::UObject* widget, Unreal::UFunction* function)
    {
        if (!live(widget)) return;
        auto* selector = find<Unreal::UClass>(selector_path);
        auto* medical = field<Unreal::FBoolProperty>(widget, STR("Medical"));
        auto* highlighted = field<Unreal::FObjectProperty>(widget, STR("HighlightedButton"));
        auto* pawn = object_field(widget, STR("As Player FP"));
        if (!selector || widget->GetClassPrivate() != selector || !owns_reload(pawn) ||
            function->GetOuterPrivate() != selector || function->GetNumParms() != 0 || function->GetParmsSize() != 0 ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !medical || medical->GetPropertyValueInContainer(widget) || !highlighted) return;

        press = {};
        if (auto* changing = field<Unreal::FBoolProperty>(pawn, STR("IsChangingAmmo")))
            changing->SetPropertyValueInContainer(pawn, false);
        auto* selected = object_field(widget, STR("HighlightedButton"));
        if (!live(selected)) return;
        auto* buttons = field<Unreal::FArrayProperty>(widget, STR("Buttons"));
        auto* entry = buttons ? Unreal::CastField<Unreal::FObjectProperty>(buttons->GetInner()) : nullptr;
        if (!entry) return;
        Unreal::FScriptArrayHelper rows(buttons, buttons->ContainerPtrToValuePtr<void>(widget));
        if (rows.Num() <= 0 || rows.Num() > 256 || entry->GetObjectPropertyValue(rows.GetRawPtr(0)) == selected) return;

        // Clearing the active choice lets stock close the UI without changing
        // inventory when the local outcome path cannot cover this receiver.
        const auto suppress_selection = [&] {
            highlighted->SetObjectPropertyValue(highlighted->ContainerPtrToValuePtr<void>(widget), nullptr);
        };
        if (!standing_autonomous(pawn) || !ordinary_can_begin_reload(pawn) || sequence == max_sequence)
            return suppress_selection();
        auto weapon = reload_weapon(pawn);
        auto* receiver = weapon.receiver.Get();
        auto* barrel = weapon.underbarrel ? object_field(receiver, STR("InputIntercept")) : receiver;
        if (weapon.guid.empty() || !barrel || object_field(widget, STR("Weapon")) != barrel)
            return suppress_selection();

        bool listed = false;
        for (int index = 1; index < rows.Num(); ++index)
            if (entry->GetObjectPropertyValue(rows.GetRawPtr(index)) == selected) { listed = true; break; }
        const auto* item = field<Unreal::FStructProperty>(selected, STR("Item"));
        auto* item_schema = item ? item->GetStruct().Get() : nullptr;
        auto* cls = item_schema ? Unreal::CastField<Unreal::FClassProperty>(item_schema->GetPropertyByNameInChain(
            STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"))) : nullptr;
        auto* ammo = cls && listed ? Unreal::Cast<Unreal::UClass>(cls->GetObjectPropertyValue(
            cls->ContainerPtrToValuePtr<void>(item->ContainerPtrToValuePtr<void>(selected)))) : nullptr;
        auto* save = ordinary.save.Get();
        reload::observe_local_result();
        if (ammo && !weapon.underbarrel && local_result.unsent.empty() && ordinary_matches(pawn) &&
            weapons::can_queue_local_reload(pawn, save) && items::begin_local_reload(pawn, save, weapon.guid, ammo))
        {
            pending = {};
            local_result = {pawn, Clock::now() + result_timeout};
            return;
        }

        suppress_selection();
        auto* ammo_base = find<Unreal::UClass>(ammo_path);
        if (ammo && ammo_base && ammo != ammo_base && ammo->IsChildOf(ammo_base))
        {
            pending = {pawn, Clock::now() + intent_timeout, std::move(weapon), RC::to_utf8_string(ammo->GetPathName())};
            ++sequence;
            publish_intent(pawn);
        }
    }

    struct ForwardedWrapper
    {
        Unreal::UObject* pawn{};
        Unreal::UFunction* function{};
        const Unreal::FFrame* frame{};
    };
    thread_local ForwardedWrapper forwarded;

    void finish_forwarded_wrapper(Unreal::UObject* pawn, Unreal::UFunction* function, const Unreal::FFrame* frame)
    {
        if (forwarded.pawn == pawn && forwarded.function == function && forwarded.frame == frame) forwarded = {};
    }

    void intercept(Iteration& iteration, Unreal::UObject* pawn, Unreal::UFunction* function, const void* parameters,
        const Unreal::FFrame* frame)
    {
        if (!installed.load(std::memory_order_acquire) || !Unreal::IsInGameThreadRaw() || !pawn || !function ||
            (forwarded.pawn == pawn && forwarded.function == function)) return;

        static const auto names = [] {
            std::array<Unreal::FName, event_paths.size()> result;
            std::ranges::transform(event_paths, result.begin(), [](const auto* raw) {
                const std::basic_string_view<Unreal::TCHAR> path{raw};
                return Unreal::FName{path.substr(path.rfind(':') + 1).data()};
            });
            return result;
        }();
        static const Unreal::FName close_name{STR("Close")}, selector_name{STR("AmmoTypeSelect_C")};
        const auto name = function->GetFName();
        const auto match = std::ranges::find(names, name);
        const auto* declaring_type = name == close_name ? function->GetOuterPrivate() : nullptr;
        const bool closing = declaring_type && declaring_type == pawn->GetClassPrivate() &&
            declaring_type->GetFName() == selector_name;
        if ((match == names.end() && !closing) || iteration.OriginalFunctionCallPrevented()) return;

        if (!schema.pawn.Get())
        {
            const auto now = Clock::now();
            if (now >= next_lookup)
            {
                next_lookup = now + std::chrono::milliseconds(250);
                schema = {};
                bind_schema();
            }
        }
        if (closing)
        {
            close_selector(pawn, function);
            return;
        }
        const auto index = match - names.begin();
        const auto& event = schema.events[index];
        if (event.function.Get() != function || !owns_reload(pawn)) return;
        // ProcessEvent and the Blueprint dispatcher can see the same wrapper.
        // Track the outer stock call so the inner hook never consumes its edge.
        const auto allow_stock_wrapper = [&] { forwarded = {pawn, function, frame}; };
        const bool valid_event = parameters && event.elapsed && event.triggered && event.source &&
            schema.input.Get() && standing_autonomous(pawn) &&
            event.source->GetObjectPropertyValue(event.source->ContainerPtrToValuePtr<void>(parameters)) == schema.input.Get();
        const auto elapsed = valid_event ? event.elapsed->GetPropertyValueInContainer(parameters) : -1.0f;
        const auto triggered = valid_event ? event.triggered->GetPropertyValueInContainer(parameters) : -1.0f;
        if (!std::isfinite(elapsed) || elapsed < 0 || !std::isfinite(triggered) || triggered < 0)
        {
            iteration.PreventOriginalFunctionCall();
            cancel_press();
            return;
        }

        const auto now = Clock::now();
        auto* changing_ammo = field<Unreal::FBoolProperty>(pawn, STR("IsChangingAmmo"));
        if (index == 2 && changing_ammo && changing_ammo->GetPropertyValueInContainer(pawn))
        {
            // The stock Completed wrapper only clears this flag while the selector is open.
            cancel_press();
            allow_stock_wrapper();
            return;
        }
        const bool current = press.pawn.Get() == pawn && now < press.expires;
        if (index == 1 && current && press.weapon.matches(reload_weapon(pawn)))
        {
            // Triggered opens the stock selector at its original threshold.
            if (press.runs_locally)
            {
                items::clear_local_reload();
                press.runs_locally = false;
            }
            press.expires = now + press_timeout;
            allow_stock_wrapper();
            return;
        }

        if (index == 0)
        {
            cancel_press();
            reload::observe_local_result();
            if (ordinary_can_begin_reload(pawn))
            {
                press.weapon = reload_weapon(pawn);
                if (!press.weapon.guid.empty())
                {
                    press.pawn = pawn;
                    press.expires = now + press_timeout;
                    auto* save = ordinary.save.Get();
                    if (!press.weapon.underbarrel && local_result.unsent.empty() && ordinary_matches(pawn) &&
                        weapons::can_queue_local_reload(pawn, save))
                    {
                        clear_local_result();
                        press.runs_locally = items::begin_local_reload(pawn, save, press.weapon.guid);
                        if (press.runs_locally)
                        {
                            allow_stock_wrapper();
                            return;
                        }
                    }
                }
            }
            iteration.PreventOriginalFunctionCall();
            return;
        }
        if (current && index == 2 && press.runs_locally && press.weapon.matches(reload_weapon(pawn)))
        {
            press = {};
            local_result = {pawn, now + result_timeout};
            allow_stock_wrapper();
            return;
        }

        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        if (!current || index != 2 || sequence == max_sequence)
        {
            if (index == 2) cancel_press();
            return;
        }
        auto started = std::exchange(press, {});
        if (started.runs_locally)
        {
            items::clear_local_reload();
            return;
        }
        if (!ordinary_can_begin_reload(pawn) || !started.weapon.matches(reload_weapon(pawn))) return;
        pending = {started.pawn, now + intent_timeout, std::move(started.weapon)};
        ++sequence;
        publish_intent(pawn);
    }

    struct StructParameter
    {
        Unreal::FStructProperty* property;
        void* parameters;
        StructParameter(Unreal::FStructProperty* property, void* parameters) : property(property), parameters(parameters)
        {
            property->InitializeValue_InContainer(parameters);
        }
        ~StructParameter() { property->DestroyValue_InContainer(parameters); }
        StructParameter(const StructParameter&) = delete;
        StructParameter& operator=(const StructParameter&) = delete;
    };

    struct InputValueFactory
    {
        Unreal::UObject* library{};
        Unreal::UFunction* function{};
        Unreal::FDoubleProperty* x{};
        Unreal::FEnumProperty* type{};
        Unreal::FStructProperty* output{};

        bool bind(Unreal::UObject* action, Unreal::UScriptStruct* value_type)
        {
            library = find<Unreal::UObject>(STR("/Script/EnhancedInput.Default__EnhancedInputLibrary"));
            function = find<Unreal::UFunction>(STR("/Script/EnhancedInput.EnhancedInputLibrary:MakeInputActionValueOfType"));
            if (!library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !function ||
                function->GetOuterPrivate() != library->GetClassPrivate() || !function->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
                function->HasAnyFunctionFlags(Unreal::FUNC_Net) || function->GetNumParms() != 5 || function->GetParmsSize() != 0x40)
                return false;
            x = input<Unreal::FDoubleProperty>(function, STR("X"), 0);
            type = input<Unreal::FEnumProperty>(function, STR("ValueType"), 0x18);
            output = field<Unreal::FStructProperty>(function, STR("ReturnValue"));
            auto* action_type = field<Unreal::FEnumProperty>(action, STR("ValueType"));
            auto* enum_type = find<Unreal::UEnum>(STR("/Script/EnhancedInput.EInputActionValueType"));
            auto* number = action_type ? action_type->GetUnderlyingProperty() : nullptr;
            return x && input<Unreal::FDoubleProperty>(function, STR("Y"), 0x08) &&
                input<Unreal::FDoubleProperty>(function, STR("Z"), 0x10) && enum_type && type && type->GetEnum().Get() == enum_type &&
                type->GetSize() == 1 && type->GetUnderlyingProperty() && type->GetUnderlyingProperty()->GetSize() == 1 &&
                action_type && action_type->GetEnum().Get() == enum_type && number && number->GetSize() == 1 &&
                number->GetUnsignedIntPropertyValue(action_type->ContainerPtrToValuePtr<void>(action)) == 0 &&
                output && output == function->GetReturnProperty() && output->GetOffset_Internal() == 0x20 &&
                output->GetSize() == 0x20 && output->GetStruct().Get() == value_type;
        }

        void fill(Unreal::FStructProperty* destination, void* event, bool pressed) const
        {
            alignas(std::max_align_t) std::array<std::byte, 0x40> builder{};
            StructParameter result(output, builder.data());
            // Zero-valued Y, Z and EInputActionValueType::Boolean are already initialized.
            x->SetPropertyValueInContainer(builder.data(), pressed ? 1.0 : 0.0);
            library->ProcessEvent(function, builder.data());
            destination->CopyCompleteValue(destination->ContainerPtrToValuePtr<void>(event),
                output->ContainerPtrToValuePtr<void>(builder.data()));
        }
    };

    void dispatch_fixture(Unreal::UObject* pawn, const InputEvent& event, const InputValueFactory& factory,
                          bool pressed, float seconds = -1.0f)
    {
        alignas(std::max_align_t) std::array<std::byte, 0x30> parameters{};
        StructParameter value(event.value, parameters.data());
        factory.fill(event.value, parameters.data(), pressed);
        const auto duration = seconds >= 0 ? seconds : pressed ? 0.0f : 0.3f;
        event.elapsed->SetPropertyValueInContainer(parameters.data(), duration);
        event.triggered->SetPropertyValueInContainer(parameters.data(), duration);
        event.source->SetObjectPropertyValue(event.source->ContainerPtrToValuePtr<void>(parameters.data()), schema.input.Get());
        pawn->ProcessEvent(static_cast<Unreal::UFunction*>(event.function.Get()), parameters.data());
    }

    reload::FixtureResult probe_stock_input(Unreal::UObject* pawn, std::string_view edge)
    {
        if (!edge.empty() && edge != "start" && edge != "cancel" && edge != "hold")
            return {false, "native_guest_reload_fixture_scope_unavailable"};
        schema = {};
        bind_schema();
        if (!owns_reload(pawn) || !standing_autonomous(pawn))
            return {false, "native_guest_reload_fixture_exact_local_client_required"};
        const auto now = Clock::now();
        const bool pressed = press.pawn.Get() == pawn && now < press.expires;
        if ((edge == "cancel" ? !pressed : pressed) || sequence == max_sequence)
            return {false, "native_guest_reload_fixture_input_busy"};
        const auto& started = schema.events[0];
        const auto& completed = schema.events[2];
        const auto valid_event = [](const InputEvent& event) {
            return event.function.Get() && event.value && event.elapsed && event.triggered && event.source;
        };
        InputValueFactory factory;
        if (!valid_event(started) || !valid_event(completed) || !live(schema.input.Get()) ||
            started.value->GetStruct().Get() != completed.value->GetStruct().Get() ||
            !factory.bind(schema.input.Get(), started.value->GetStruct().Get()))
            return {false, "native_guest_reload_fixture_wrapper_schema_unavailable"};

        const auto before = sequence;
        if (edge == "cancel")
        {
            dispatch_fixture(pawn, completed, factory, false);
            const bool cancelled = !press.pawn.Get() && !pending.pawn.Get() && sequence == before;
            return {cancelled, cancelled ? "stock_cancelled" : "stock_reload_was_not_cancelled", sequence, 2};
        }
        press = {};
        pending = {};
        dispatch_fixture(pawn, started, factory, true);
        if (press.pawn.Get() != pawn || sequence != before)
        {
            press = {};
            pending = {};
            return {false, "native_guest_reload_fixture_started_not_guarded"};
        }
        if (edge == "start") return {true, "stock_started", sequence, 2};
        if (edge == "hold")
        {
            const auto& triggered = schema.events[1];
            if (!valid_event(triggered) || triggered.value->GetStruct().Get() != started.value->GetStruct().Get())
                return {false, "native_guest_reload_fixture_wrapper_schema_unavailable"};
            dispatch_fixture(pawn, triggered, factory, true, 0.35f);
            auto* changing = field<Unreal::FBoolProperty>(pawn, STR("IsChangingAmmo"));
            if (!changing || !changing->GetPropertyValueInContainer(pawn))
                return {false, "native_guest_reload_fixture_selector_did_not_open"};
            return {true, "stock_selector_opened", sequence, 2};
        }
        const bool local = press.runs_locally;
        dispatch_fixture(pawn, completed, factory, false);
        if (local && !press.pawn.Get() && local_result.pawn.Get() == pawn && sequence == before && owns_reload(pawn))
            return {true, "stock_reloading_locally", sequence, 2};
        if (press.pawn.Get() || pending.pawn.Get() != pawn || sequence != before + 1 || !owns_reload(pawn))
        {
            press = {};
            pending = {};
            return {false, "native_guest_reload_fixture_completed_not_guarded"};
        }
        return {true, "stock_pressed", sequence, 2};
    }

    int fixture_result(const Lua& lua, const reload::FixtureResult& result)
    {
        lua.set_bool(result.accepted);
        lua.set_string(result.message);
        if (!result.accepted) return 2;
        lua.set_integer(static_cast<std::int64_t>(result.sequence));
        lua.set_integer(result.wrappers);
        return 4;
    }

    int probe_input(const Lua& lua)
    {
        if (!fixture_enabled() || !Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            (lua.get_stack_size() != 1 && lua.get_stack_size() != 2) || !lua.is_integer(1) ||
            (lua.get_stack_size() == 2 && !lua.is_string(2)))
            return fixture_result(lua, {false, "native_guest_reload_fixture_scope_unavailable"});
        const auto edge = lua.get_stack_size() == 2 ? lua.get_string(2) : std::string{};
        const auto address = lua.get_integer(1);
        if (address <= 0) return fixture_result(lua, {false, "native_guest_reload_fixture_exact_pawn_required"});
        Unreal::UObject* pawn = nullptr;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* candidate, int, int) {
            if (reinterpret_cast<std::intptr_t>(candidate) != address) return RC::LoopAction::Continue;
            pawn = candidate;
            return RC::LoopAction::Break;
        });
        return fixture_result(lua, probe_stock_input(pawn, edge));
    }

    int read_intent(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 0 || !installed.load(std::memory_order_acquire)) return 0;
        auto* pawn = pending.pawn.Get();
        if (!pawn || Clock::now() >= pending.expires || !local_client(pawn) || !standing_autonomous(pawn)) return 0;
        auto* receiver = object_field(pawn, STR("EquipedItem"));
        if (!receiver || receiver != pending.weapon.receiver.Get() ||
            (object_field(receiver, STR("InputIntercept")) != nullptr) != pending.weapon.underbarrel) return 0;
        lua.set_integer(static_cast<std::int64_t>(sequence));
        lua.set_integer(reinterpret_cast<std::intptr_t>(pawn));
        lua.set_string(pending.weapon.guid);
        lua.set_string(pending.weapon.underbarrel ? "loki" : "primary");
        if (pending.ammo.empty()) return 4;
        lua.set_string(pending.ammo);
        return 5;
    }

    int clear_intent(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw())
        {
            press = {};
            pending = {};
        }
        return 0;
    }
}

namespace silverfish::native_guest_reload_input
{
    std::optional<Intent> observe_ordinary(const session_observation::Snapshot& snapshot)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            lua_owner.load(std::memory_order_acquire)) return {};
        const auto visit = native_guest_join::ordinary_visit(snapshot);
        if (!visit)
        {
            retire_ordinary();
            return {};
        }
        const auto& pawn = snapshot.pawns.front();
        if (ordinary.pawn.Get() != pawn.actor || ordinary.controller.Get() != snapshot.controller ||
            ordinary.world.Get() != snapshot.world || ordinary.driver.Get() != snapshot.driver ||
            ordinary.connection.Get() != snapshot.server_connection || ordinary.save.Get() != visit->save ||
            ordinary.session != visit->session || ordinary.visit != visit->visit ||
            ordinary.map != visit->map || ordinary.scope != visit->scope || ordinary.name != pawn.name)
        {
            retire_ordinary();
            ordinary.pawn = pawn.actor;
            ordinary.controller = snapshot.controller;
            ordinary.world = snapshot.world;
            ordinary.driver = snapshot.driver;
            ordinary.connection = snapshot.server_connection;
            ordinary.save = visit->save;
            ordinary.session = visit->session;
            ordinary.visit = visit->visit;
            ordinary.map = visit->map;
            ordinary.scope = visit->scope;
            ordinary.name = pawn.name;
        }
        if (pending.pawn.Get() != pawn.actor || Clock::now() >= pending.expires || !ordinary_matches(pawn.actor) ||
            !standing_autonomous(pawn.actor) || !pending.weapon.matches(reload_weapon(pawn.actor))) return {};
        return Intent{sequence, pending.weapon.guid, pending.ammo, pending.weapon.underbarrel};
    }

    bool local_result_pending()
    {
        return local_result.expires != Clock::time_point{};
    }

    void observe_local_result()
    {
        if (!local_result_pending() || !Unreal::IsInGameThreadRaw()) return;
        auto* pawn = local_result.pawn.Get();
        if (!ordinary_matches(pawn) || (local_result.unsent.empty() && Clock::now() >= local_result.expires))
        {
            clear_local_result();
            return;
        }
        auto* save = ordinary.save.Get();
        if (local_result.unsent.empty())
            local_result.unsent = items::read_local_reload(pawn, save);
        if (!local_result.unsent.empty() && weapons::queue_local_reload(pawn, save, local_result.unsent))
            local_result.unsent.clear();
    }

    void retire_ordinary()
    {
        if (!Unreal::IsInGameThreadRaw() || ordinary.scope.empty()) return;
        ordinary = {};
        press = {};
        pending = {};
        clear_local_result();
    }

    FixtureResult probe_ordinary(Unreal::UWorld* world, std::string_view pawn_name)
    {
        if (!fixture_enabled() || !Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            lua_owner.load(std::memory_order_acquire) || !world || ordinary.world.Get() != world ||
            ordinary.name != pawn_name || !ordinary_matches(ordinary.pawn.Get()))
            return {false, "native_guest_reload_fixture_scope_unavailable"};
        return probe_stock_input(ordinary.pawn.Get(), {});
    }

    void install_hooks()
    {
        if (!enabled() || installed.load(std::memory_order_acquire)) return;
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& iteration, Unreal::UObject* object, Unreal::UFunction* function, void* arguments) {
                intercept(iteration, object, function, arguments, nullptr);
            }, {false, false, owner, STR("Guard the stock local guest reload input")});
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& iteration, Unreal::UObject* object, Unreal::FFrame& frame, void*) {
                intercept(iteration, object, frame.Node(), frame.Locals(), &frame);
            }, {false, false, owner, STR("Guard Blueprint guest reload input")});
        callbacks[2] = Hook::RegisterProcessEventPostCallback(
            [](Iteration&, Unreal::UObject* object, Unreal::UFunction* function, void*) {
                finish_forwarded_wrapper(object, function, nullptr);
            }, {false, false, owner, STR("Retire forwarded stock guest reload input")});
        callbacks[3] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            [](Iteration&, Unreal::UObject* object, Unreal::FFrame& frame, void*) {
                if (forwarded.pawn) finish_forwarded_wrapper(object, frame.Node(), &frame);
            }, {false, false, owner, STR("Retire forwarded Blueprint guest reload input")});
        if (std::ranges::find(callbacks, Hook::ERROR_ID) == callbacks.end())
            installed.store(true, std::memory_order_release);
        else
            uninstall_hooks();
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        lua_owner.store(false, std::memory_order_release);
        retire_ordinary();
        for (auto& id : callbacks)
        {
            if (id != Hook::ERROR_ID) Hook::UnregisterCallback(id);
            id = Hook::ERROR_ID;
        }
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        lua_owner.store(true, std::memory_order_release);
        lua.register_function("SilverfishReadNativeGuestReloadIntent", read_intent);
        lua.register_function("SilverfishClearNativeGuestReloadIntent", clear_intent);
        if (fixture_enabled()) lua.register_function("SilverfishProbeNativeGuestReloadInput", probe_input);
    }
}
