#include "resident_party_view.hpp"

#include "guest_join.hpp"
#include "host_resume.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"
#include "stock_alert.hpp"
#include "stock_footsteps.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <string>

#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FHitResult.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/FWorldContext.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    namespace party = silverfish::native_resident_party_view;
    namespace guest = silverfish::native_guest_join;
    namespace host = silverfish::native_host_resume;
    namespace save_scope = silverfish::native_save_scope;
    namespace session = silverfish::session_observation;
    namespace engine = silverfish::weather_reflection;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Byte = std::uint8_t;

    constexpr auto player_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto movement_path = STR("/Script/Engine.CharacterMovementComponent");
    constexpr auto connection_path = STR("/Script/Engine.NetConnection");
    constexpr std::string_view title = "/Game/Classes/Maps/MainMenu_P";
    constexpr Byte autonomous = 2, authority = 3;

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables();
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(excluded);
    }

    template<class T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template<class T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    std::optional<bool> flag(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(object, name);
        return property ? std::optional{property->GetPropertyValueInContainer(object)} : std::nullopt;
    }

    bool read_role(U::UObject* object, Byte expected)
    {
        auto* role = field<U::FByteProperty>(object, STR("Role"));
        return role && role->GetPropertyValueInContainer(object) == expected;
    }

    bool exact_class(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() == find<U::UClass>(path);
    }

    bool actor_here(U::UObject* object, U::UWorld* world)
    {
        return live(world) && live(object) && static_cast<U::AActor*>(object)->GetWorld() == world &&
            flag(object, STR("bActorIsBeingDestroyed")) == false;
    }

    Byte expected_role(party::Seat seat)
    {
        return seat == party::Seat::guest ? autonomous : authority;
    }

    bool selected_connection(U::UObject* controller, U::UObject* driver)
    {
        auto* peer = object_field(controller, STR("Player"));
        auto* type = find<U::UClass>(connection_path);
        return type && live(peer) && peer->IsA(type) && object_field(peer, STR("Driver")) == driver &&
            object_field(peer, STR("PlayerController")) == controller && object_field(peer, STR("OwningActor")) == controller;
    }

    bool local_owner(U::UObject* controller)
    {
        auto* player = object_field(controller, STR("Player"));
        auto* type = find<U::UClass>(STR("/Script/Engine.LocalPlayer"));
        return type && live(player) && player->IsA(type) && object_field(player, STR("PlayerController")) == controller;
    }

    bool host_visit(std::string_view visit)
    {
        std::uint64_t value{};
        const auto* end = visit.data() + visit.size();
        const auto parsed = std::from_chars(visit.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end && value > 0 && value < (1ULL << 53);
    }

    std::string_view qualification_error(const party::Target& target)
    {
        const auto& [world, driver, server, pawn, controller, save, canonical, scope, visit, map, seat] = target;
        if (!available() || !live(world) || scope.empty() || visit.empty() || map.empty() || map == title)
            return "party_projection_world_unavailable";
        if (!live(driver) || object_field(world, STR("NetDriver")) != driver || object_field(driver, STR("World")) != world ||
            object_field(driver, STR("ServerConnection")) != server)
            return "party_projection_driver_changed";

        if (seat == party::Seat::guest)
        {
            if (!live(server) || object_field(server, STR("Driver")) != driver ||
                !guest::clock_visit_matches(world, visit, map) || save_scope::selected_id() != scope)
                return "party_projection_guest_visit_changed";
        }
        else if (server || !host_visit(visit) || !host::ordinary_active() || save_scope::selected_id() != scope ||
            session::world_package(world) != map)
            return "party_projection_host_visit_changed";

        if (!exact_class(pawn, player_path) || !actor_here(pawn, world) ||
            !read_role(pawn, expected_role(seat)) || flag(pawn, STR("Dead")) != false)
            return "party_projection_pawn_unavailable";
        if (!exact_class(controller, controller_path) || !actor_here(controller, world) ||
            !read_role(controller, expected_role(seat)) || object_field(pawn, STR("Controller")) != controller ||
            object_field(controller, STR("Pawn")) != pawn)
            return "party_projection_possession_changed";
        if (!exact_class(save, save_path) || object_field(pawn, STR("Save")) != save)
            return "party_projection_pawn_save_changed";

        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* view = object_field(instance, STR("SaveSlot_Ref"));
        if (!exact_class(instance, instance_path) || !exact_class(view, save_path))
            return "party_projection_game_save_unavailable";
        if (seat == party::Seat::host_guest)
        {
            // The authenticated detached roster already established possession
            // and network readiness. Loading is meaningful on the local UI.
            if (!selected_connection(controller, driver)) return "party_projection_detached_connection_changed";
            return canonical == view && save != view ? std::string_view{} : "party_projection_detached_save_changed";
        }
        if (!local_owner(controller)) return "party_projection_local_owner_changed";
        if (flag(controller, STR("Loading")) != false) return "party_projection_local_controller_loading";
        if (save != view || (seat == party::Seat::host ? canonical != view : canonical && canonical != view))
            return "party_projection_local_save_changed";
        return {};
    }

    U::UFunction* method(U::UObject* owner, const U::TCHAR* path, int parameters, int size, bool native)
    {
        auto* result = find<U::UFunction>(path);
        auto* type = result ? U::Cast<U::UClass>(result->GetOuterPrivate()) : nullptr;
        return type && owner->IsA(type) && owner->GetClassPrivate()->GetFunctionByNameInChain(result->GetFName()) == result &&
            !result->GetReturnProperty() && result->GetNumParms() == parameters && result->GetParmsSize() == size &&
            !result->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) &&
            result->HasAnyFunctionFlags(U::FUNC_Native) == native ? result : nullptr;
    }

    struct Number
    {
        U::FDoubleProperty* wide{};
        U::FFloatProperty* narrow{};

        explicit operator bool() const { return wide || narrow; }
        double get(U::UObject* owner) const
        {
            return wide ? wide->GetPropertyValueInContainer(owner) : narrow->GetPropertyValueInContainer(owner);
        }
        double rounded(double value) const { return wide ? value : static_cast<float>(value); }
        void set(U::UObject* owner, double value) const
        {
            if (wide) wide->SetPropertyValueInContainer(owner, value);
            else narrow->SetPropertyValueInContainer(owner, static_cast<float>(value));
        }
    };

    Number number(U::UObject* object, const U::TCHAR* name)
    {
        return {field<U::FDoubleProperty>(object, name), field<U::FFloatProperty>(object, name)};
    }

    struct Physiology
    {
        std::array<Number, 3> pawn_speed, movement_value;
        U::FIntProperty* jump_count{};
        U::FBoolProperty *blocked{}, *holding_crouch{}, *crouched{}, *wants_crouch{},
            *holding_jump{}, *sprinting{}, *pressed_jump{}, *aiming{};
        U::UFunction *crouch{}, *uncrouch{}, *stop_jump{}, *cancel_scope{}, *net_update{};
    };

    struct Prior
    {
        std::array<double, 3> pawn_speed, movement_value;
        int jump_count{};
        bool blocked{}, holding_crouch{}, crouched{}, wants_crouch{};
        double cap{};
    };

    struct Binding
    {
        U::FWeakObjectPtr world, driver, server, pawn, controller, save, canonical, movement;
        std::string scope, visit, map;
        party::Seat seat{};
        Physiology physiology;
        Prior prior{};
        std::uint64_t injury{};
    };

    constexpr auto binding_limit = session::host_roster_limit + 1;
    std::array<std::optional<Binding>, binding_limit> bindings;
    U::FWeakObjectPtr gated_pawn, gated_controller;
    std::array<Hook::GlobalCallbackId, 4> callbacks{
        Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID
    };
    bool installed{};

    U::UObject* movement_of(U::AActor* pawn)
    {
        auto* movement = object_field(pawn, STR("CharacterMovement"));
        auto* type = find<U::UClass>(movement_path);
        return live(movement) && type && movement->IsA(type) && movement->GetOuterPrivate() == pawn ? movement : nullptr;
    }

    bool crouch_parameter(U::UFunction* call)
    {
        auto* simulated = field<U::FBoolProperty>(call, STR("bClientSimulation"));
        return simulated && simulated->GetOffset_Internal() == 0 && simulated->GetSize() == sizeof(Byte) &&
            simulated->HasAnyPropertyFlags(U::CPF_Parm) && !simulated->HasAnyPropertyFlags(U::CPF_OutParm);
    }

    std::optional<Physiology> stock_physiology(U::AActor* pawn, U::UObject* movement, bool server)
    {
        if (!movement) return {};
        Physiology result{
            {number(pawn, STR("Speed_Walking")), number(pawn, STR("Speed_Crouching")), number(pawn, STR("Speed_Sprinting"))},
            {number(movement, STR("MaxWalkSpeed")), number(movement, STR("MaxWalkSpeedCrouched")), number(movement, STR("JumpZVelocity"))},
            field<U::FIntProperty>(pawn, STR("JumpMaxCount")),
            field<U::FBoolProperty>(pawn, STR("IsWeaponBlocked")), field<U::FBoolProperty>(pawn, STR("HoldingCrouch")),
            field<U::FBoolProperty>(pawn, STR("bIsCrouched")), field<U::FBoolProperty>(movement, STR("bWantsToCrouch")),
            field<U::FBoolProperty>(pawn, STR("HoldingJump")), field<U::FBoolProperty>(pawn, STR("Sprinting")),
            field<U::FBoolProperty>(pawn, STR("bPressedJump")), field<U::FBoolProperty>(pawn, STR("Aiming")),
            method(pawn, STR("/Script/Engine.Character:Crouch"), 1, sizeof(Byte), true),
            method(pawn, STR("/Script/Engine.Character:UnCrouch"), 1, sizeof(Byte), true),
            method(pawn, STR("/Script/Engine.Character:StopJumping"), 0, 0, true),
            method(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:CancelScope"), 0, 0, false),
            server ? method(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0, true) : nullptr,
        };
        const auto valid_number = [](const Number& value) { return static_cast<bool>(value); };
        if (!std::ranges::all_of(result.pawn_speed, valid_number) || !std::ranges::all_of(result.movement_value, valid_number) ||
            !result.jump_count || !result.blocked || !result.holding_crouch || !result.crouched || !result.wants_crouch ||
            !result.holding_jump || !result.sprinting || !result.pressed_jump || !result.aiming ||
            !crouch_parameter(result.crouch) || !crouch_parameter(result.uncrouch) ||
            !result.stop_jump || !result.cancel_scope || (server && !result.net_update)) return {};
        return result;
    }

    std::optional<Prior> read_prior(const Physiology& schema, U::AActor* pawn, U::UObject* movement)
    {
        Prior result;
        for (std::size_t i = 0; i < result.pawn_speed.size(); ++i)
        {
            result.pawn_speed[i] = schema.pawn_speed[i].get(pawn);
            result.movement_value[i] = schema.movement_value[i].get(movement);
        }
        const auto sane = [](double value) { return std::isfinite(value) && value >= 0 && value <= 100000; };
        if (!std::ranges::all_of(result.pawn_speed, sane) || !std::ranges::all_of(result.movement_value, sane)) return {};
        const auto speed = result.movement_value[1] > 0 ? result.movement_value[1] : result.pawn_speed[1];
        if (speed <= 0) return {};
        result.cap = speed * .5;
        result.jump_count = schema.jump_count->GetPropertyValueInContainer(pawn);
        result.blocked = schema.blocked->GetPropertyValueInContainer(pawn);
        result.holding_crouch = schema.holding_crouch->GetPropertyValueInContainer(pawn);
        result.crouched = schema.crouched->GetPropertyValueInContainer(pawn);
        result.wants_crouch = schema.wants_crouch->GetPropertyValueInContainer(movement);
        return result;
    }

    bool same_owner(const Binding& bound, const party::Target& target)
    {
        return bound.world.Get() == target.world && bound.driver.Get() == target.driver &&
            bound.server.Get() == target.server_connection && bound.pawn.Get() == target.pawn &&
            bound.controller.Get() == target.controller && bound.save.Get() == target.save &&
            bound.canonical.Get() == target.canonical_save && bound.scope == target.scope &&
            bound.visit == target.visit && bound.map == target.map && bound.seat == target.seat;
    }

    void refresh_gate()
    {
        gated_pawn.Reset();
        gated_controller.Reset();
        for (const auto& bound : bindings)
        {
            if (bound && (bound->seat == party::Seat::host || bound->seat == party::Seat::guest))
            {
                gated_pawn = bound->pawn;
                gated_controller = bound->controller;
                return;
            }
        }
    }

    void invoke_crouch(U::AActor* pawn, U::UFunction* call)
    {
        Byte args{}; // bClientSimulation is false for a real local or authoritative pawn.
        pawn->ProcessEvent(call, &args);
    }

    bool body_still_owned(const Binding& bound, U::AActor* pawn, U::UObject* movement)
    {
        return pawn && movement && actor_here(pawn, U::Cast<U::UWorld>(bound.world.Get())) &&
            live(movement) && movement->GetOuterPrivate() == pawn && object_field(pawn, STR("CharacterMovement")) == movement;
    }

    bool session_still_owned(const Binding& bound)
    {
        auto* world = U::Cast<U::UWorld>(bound.world.Get());
        auto* pawn = U::Cast<U::AActor>(bound.pawn.Get());
        auto* driver = bound.driver.Get();
        if (!live(world) || !actor_here(pawn, world) || !live(driver) || !read_role(pawn, expected_role(bound.seat)) ||
            object_field(world, STR("NetDriver")) != driver || object_field(driver, STR("ServerConnection")) != bound.server.Get())
            return false;
        if (bound.seat == party::Seat::guest)
        {
            if (!guest::clock_visit_matches(world, bound.visit, bound.map)) return false;
        }
        else if (!host::ordinary_active() || save_scope::selected_id() != bound.scope) return false;

        auto* controller = bound.controller.Get();
        return actor_here(controller, world) && object_field(controller, STR("Pawn")) == pawn &&
            object_field(pawn, STR("Controller")) == controller && object_field(pawn, STR("Save")) == bound.save.Get() &&
            flag(pawn, STR("Dead")) == false;
    }

    void unwind(Binding& bound)
    {
        auto* pawn = U::Cast<U::AActor>(bound.pawn.Get());
        auto* movement = bound.movement.Get();
        if (!body_still_owned(bound, pawn, movement)) return;

        const auto& schema = bound.physiology;
        const auto& prior = bound.prior;
        for (std::size_t i = 0; i < prior.pawn_speed.size(); ++i)
        {
            const auto& pawn_value = schema.pawn_speed[i];
            const auto& move_value = schema.movement_value[i];
            if (pawn_value.get(pawn) == pawn_value.rounded(prior.pawn_speed[i] * .5))
                pawn_value.set(pawn, prior.pawn_speed[i]);
            if (move_value.get(movement) == move_value.rounded(i == 2 ? 0 : prior.cap))
                move_value.set(movement, prior.movement_value[i]);
        }
        if (!schema.jump_count->GetPropertyValueInContainer(pawn))
            schema.jump_count->SetPropertyValueInContainer(pawn, prior.jump_count);
        if (schema.blocked->GetPropertyValueInContainer(pawn))
            schema.blocked->SetPropertyValueInContainer(pawn, prior.blocked);
        if (schema.holding_crouch->GetPropertyValueInContainer(pawn))
            schema.holding_crouch->SetPropertyValueInContainer(pawn, prior.holding_crouch);
        if (!prior.crouched && !prior.wants_crouch && schema.wants_crouch->GetPropertyValueInContainer(movement))
        {
            if (read_role(pawn, expected_role(bound.seat)) && flag(pawn, STR("Dead")) == false)
                invoke_crouch(pawn, schema.uncrouch);
            else
                schema.wants_crouch->SetPropertyValueInContainer(movement, false);
        }
    }

    void close_local_inventory(const Binding& bound)
    {
        auto* controller = bound.controller.Get();
        auto* stack = field<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* item = stack ? U::CastField<U::FObjectProperty>(stack->GetInner()) : nullptr;
        if (!item || item->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/UMG.UserWidget"))) return;
        U::FScriptArrayHelper rows(stack, stack->ContainerPtrToValuePtr<void>(controller));
        if (rows.Num() != 1) return;
        auto* menu = item->GetObjectPropertyValue(rows.GetRawPtr(0));
        if (!exact_class(menu, STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C")) ||
            menu->GetWorld() != bound.world.Get()) return;
        engine::Call owner{menu, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
        engine::Call pawn{menu, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, sizeof(void*)};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.PlayerController"), true) ||
            !pawn.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return;
        owner.invoke(menu);
        pawn.invoke(menu);
        if (owner.output(0) != controller || pawn.output(0) != bound.pawn.Get() ||
            engine::read_bool(menu, STR("/Script/UMG.Widget:IsInViewport")) != true || !session_still_owned(bound)) return;

        auto* close = method(controller, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"),
            1, sizeof(Byte), false);
        auto* success = field<U::FBoolProperty>(close, STR("Success"));
        if (!success || success->GetOffset_Internal() != 0 || success->GetSize() != sizeof(Byte) ||
            !success->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return;
        Byte output{};
        controller->ProcessEvent(close, &output);
    }

    bool apply_downed(Binding& bound)
    {
        auto* pawn = U::Cast<U::AActor>(bound.pawn.Get());
        auto* movement = bound.movement.Get();
        const auto& schema = bound.physiology;
        const auto& prior = bound.prior;
        if (!body_still_owned(bound, pawn, movement) || !session_still_owned(bound)) return false;
        if (schema.aiming->GetPropertyValueInContainer(pawn))
        {
            pawn->ProcessEvent(schema.cancel_scope, nullptr);
            if (!body_still_owned(bound, pawn, movement) || !session_still_owned(bound)) return false;
            if (schema.aiming->GetPropertyValueInContainer(pawn)) return false;
        }
        if (schema.pressed_jump->GetPropertyValueInContainer(pawn))
        {
            pawn->ProcessEvent(schema.stop_jump, nullptr);
            if (!body_still_owned(bound, pawn, movement) || !session_still_owned(bound)) return false;
        }
        schema.holding_crouch->SetPropertyValueInContainer(pawn, true);
        schema.holding_jump->SetPropertyValueInContainer(pawn, false);
        schema.sprinting->SetPropertyValueInContainer(pawn, false);
        schema.blocked->SetPropertyValueInContainer(pawn, true);
        schema.jump_count->SetPropertyValueInContainer(pawn, 0);
        for (std::size_t i = 0; i < prior.pawn_speed.size(); ++i)
        {
            schema.pawn_speed[i].set(pawn, prior.pawn_speed[i] * .5);
            schema.movement_value[i].set(movement, i == 2 ? 0 : prior.cap);
        }
        if (!schema.wants_crouch->GetPropertyValueInContainer(movement))
            invoke_crouch(pawn, schema.crouch);
        if (!body_still_owned(bound, pawn, movement) || !session_still_owned(bound) ||
            !schema.wants_crouch->GetPropertyValueInContainer(movement) ||
            !schema.blocked->GetPropertyValueInContainer(pawn) || schema.jump_count->GetPropertyValueInContainer(pawn))
            return false;
        for (std::size_t i = 0; i < prior.pawn_speed.size(); ++i)
        {
            const auto& speed = schema.pawn_speed[i];
            const auto& value = schema.movement_value[i];
            if (speed.get(pawn) != speed.rounded(prior.pawn_speed[i] * .5) ||
                value.get(movement) != value.rounded(i == 2 ? 0 : prior.cap)) return false;
        }
        if (bound.seat != party::Seat::host_guest) close_local_inventory(bound);
        return body_still_owned(bound, pawn, movement) && session_still_owned(bound);
    }

    bool stock_input(U::UObject* receiver, U::UFunction* function)
    {
        if (!function || function->GetOuterPrivate() != receiver->GetClassPrivate() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static)) return false;
        constexpr std::wstring_view prefix = L"InpActEvt_";
        constexpr std::wstring_view separator = L"_K2Node_EnhancedInputActionEvent_";
        const auto name = function->GetFName().ToString();
        const std::wstring_view view{name};
        if (!view.starts_with(prefix)) return false;
        const auto boundary = view.find(separator, prefix.size());
        if (boundary == view.npos) return false;
        const auto action = view.substr(prefix.size(), boundary - prefix.size());
        const auto suffix = view.substr(boundary + separator.size());
        return action.starts_with(L"IA_") && action != L"IA_Look" && !action.starts_with(L"IA_Move") && !suffix.empty() &&
            std::ranges::all_of(suffix, [](wchar_t value) { return value >= L'0' && value <= L'9'; });
    }

    void guard_input(Iteration& call, U::UObject* receiver, U::UFunction* function)
    {
        if (!U::IsInGameThreadRaw() || !receiver || (receiver != gated_pawn.Get() && receiver != gated_controller.Get()) ||
            call.OriginalFunctionCallPrevented()) return;
        try
        {
            auto* pawn = U::Cast<U::AActor>(gated_pawn.Get());
            if (pawn && stock_input(receiver, function) && party::downed(pawn->GetWorld(), pawn))
                call.PreventOriginalFunctionCall();
        }
        catch (const std::exception&) {}
    }

    bool install_hooks()
    {
        if (installed) return true;
        constexpr auto owner = STR("SilverfishCoopNative");
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* object, U::UFunction* function, void*) { guard_input(call, object, function); },
            {false, false, owner, STR("Block stock combat input while downed")});
        const auto script = [](Iteration& call, U::UObject* object, U::FFrame& frame, void*) {
            if (frame.Object() == object) guard_input(call, object, frame.Node());
        };
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(script,
            {false, false, owner, STR("Block stock Blueprint input while downed")});
        callbacks[2] = Hook::RegisterProcessInternalPreCallback(script,
            {false, false, owner, STR("Block internal stock input while downed")});
        callbacks[3] = Hook::RegisterLoadMapPreCallback(
            [](auto& call, U::UEngine*, U::FWorldContext& context, U::FURL, U::UPendingNetGame*, U::FString&) {
                if (!U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
                try
                {
                    if (auto* world = context.GetThisCurrentWorld().Get()) party::clear(world);
                }
                catch (const std::exception&) {}
            }, {false, true, owner, STR("Restore resident party posture before stock travel")});
        installed = std::ranges::all_of(callbacks, [](auto id) { return id != Hook::ERROR_ID; });
        if (!installed) party::uninstall_hooks();
        return installed;
    }

    void discard(std::optional<Binding>& slot)
    {
        if (!slot) return;
        auto retiring = std::move(*slot);
        slot.reset();
        refresh_gate();
        unwind(retiring);
    }

#include "resident_party_markers.inc"

    std::optional<party::View> read_view(const party::Target& target, party::State state, bool revived = false)
    {
        auto* pawn = target.pawn;
        auto* movement = movement_of(pawn);
        const auto crouched = flag(pawn, STR("bIsCrouched"));
        const auto speed = number(movement, crouched == true ? STR("MaxWalkSpeedCrouched") : STR("MaxWalkSpeed"));
        const auto jump = number(movement, STR("JumpZVelocity"));
        if (!crouched || !speed || !jump) return {};
        const double walking_speed = speed.get(movement), jump_velocity = jump.get(movement);
        if (!std::isfinite(walking_speed) || !std::isfinite(jump_velocity)) return {};
        auto* hp = field<U::FDoubleProperty>(target.save, STR("PlayerHealth"));
        if (!hp) return {};
        const auto health = hp->GetPropertyValueInContainer(target.save);
        if (!std::isfinite(health)) return {};
        return party::View{state, *crouched, walking_speed, jump_velocity, health, revived};
    }
}

party::Result party::project(const Target& target, State state, std::optional<double> health, std::uint64_t injury)
{
    if (const auto error = qualification_error(target); !error.empty()) return {{}, error};
    if (health && (!std::isfinite(*health) || (state == State::standing ? *health <= 0 : *health != 0)))
        return {{}, "party_projection_health_invalid"};
    if (state == State::downed) health.reset();

    for (auto& existing : bindings)
        if (existing && (existing->world.Get() != target.world || existing->driver.Get() != target.driver ||
            existing->scope != target.scope || existing->visit != target.visit ||
            (existing->pawn.Get() == target.pawn && !same_owner(*existing, target))))
            discard(existing);

    const auto bound = std::ranges::find_if(bindings, [&](const auto& item) { return item && same_owner(*item, target); });
    const bool applied_down = bound != bindings.end();
    if (health && !applied_down && target.seat != Seat::guest) return {{}, "party_revive_state_unavailable"};
    if (state == State::standing && (applied_down || health))
    {
        // A guest can receive an authenticated, serial-checked recovery frame
        // after missing the downed frame. Host-owned saves require our own posture.
        auto* maximum = field<U::FDoubleProperty>(target.pawn, STR("MaxHealth"));
        auto* hp = field<U::FDoubleProperty>(target.save, STR("PlayerHealth"));
        const double cap = maximum ? maximum->GetPropertyValueInContainer(target.pawn) : 0;
        const double next = health.value_or(std::min(cap, std::max(1.0, cap * .10)));
        if (!hp || !std::isfinite(cap) || next <= 0 || next > cap ||
            !read_view(target, state)) return {{}, "party_revive_health_unavailable"};
        auto* net_update = applied_down ? (*bound)->physiology.net_update : nullptr;
        if (applied_down) discard(*bound);
        if (const auto error = qualification_error(target); !error.empty()) return {{}, error};
        const double before = hp->GetPropertyValueInContainer(target.save);
        hp->SetPropertyValueInContainer(target.save, next);
        const auto after = read_view(target, state, true);
        if (!after || after->health != next)
        {
            hp->SetPropertyValueInContainer(target.save, before);
            return {{}, "party_revive_health_unverified"};
        }
        if (net_update) target.pawn->ProcessEvent(net_update, nullptr);
        return {after, {}};
    }

    if (state == State::downed && !applied_down)
    {
        auto slot = std::ranges::find_if(bindings, [](const auto& item) { return !item; });
        if (slot == bindings.end() || !install_hooks()) return {{}, "party_projection_capacity_or_hooks"};
        if (!read_view(target, state)) return {{}, "party_projection_readback_unavailable"};
        auto* movement = movement_of(target.pawn);
        const auto schema = stock_physiology(target.pawn, movement, target.seat != Seat::guest);
        const auto prior = schema ? read_prior(*schema, target.pawn, movement) : std::nullopt;
        if (!prior) return {{}, "party_projection_stock_movement_unavailable"};
        Binding next{target.world, target.driver, target.server_connection, target.pawn, target.controller,
            target.save, target.canonical_save, movement, std::string{target.scope}, std::string{target.visit},
            std::string{target.map}, target.seat, *schema, *prior, injury};
        // Stock Blueprint can travel or replace the pawn. Keep the staged
        // posture out of retained state until the exact owner reads back.
        if (!apply_downed(next))
        {
            unwind(next);
            return {{}, "party_projection_down_unverified"};
        }
        *slot = std::move(next);
        refresh_gate();
    }

    if (state == State::downed && applied_down) (*bound)->injury = injury;
    const auto readback = read_view(target, state);
    return readback ? Result{readback, {}} : Result{{}, "party_projection_readback_unavailable"};
}

bool party::downed(const Target& target)
{
    if (!qualification_error(target).empty()) return false;
    return std::ranges::any_of(bindings, [&](const auto& bound) {
        return bound && same_owner(*bound, target) && session_still_owned(*bound);
    });
}

bool party::downed(U::UWorld* world, const U::AActor* pawn)
{
    if (!U::IsInGameThreadRaw() || !world || !pawn) return false;
    return std::ranges::any_of(bindings, [&](const auto& bound) {
        return bound && bound->world.Get() == world && bound->pawn.Get() == pawn && session_still_owned(*bound);
    });
}

bool party::lease_guest_markers(const Target& viewer, std::span<const Casualty> players)
{
    if (viewer.seat != Seat::guest || players.size() > marker_limit || !qualification_error(viewer).empty()) return false;
    guest_markers = {viewer.world, viewer.pawn, viewer.driver, {}, players.size(),
        MarkerClock::now() + std::chrono::seconds{2}, std::string{viewer.visit}};
    std::ranges::copy(players, guest_markers.players.begin());
    return true;
}

std::uint64_t party::observed_casualty(U::UWorld* world, const U::AActor* viewer, const U::AActor* target)
{
    if (!available() || !world || !viewer || !target || target == viewer) return 0;
    if (world == guest_markers.world.Get() && viewer == guest_markers.pawn.Get())
    {
        if (world != marker_world.Get() || viewer != marker_viewer.Get() || MarkerClock::now() >= guest_markers.expires)
            return 0;
        const auto marker = std::ranges::find_if(markers, [target](const auto& row) { return row.pawn.Get() == target; });
        return marker == markers.end() ? 0 : marker->injury;
    }
    for (const auto& binding : bindings)
        if (binding && binding->world.Get() == world && binding->pawn.Get() == target && session_still_owned(*binding))
            return binding->injury;
    return 0;
}

bool party::visible_casualty_marker(U::UWorld* world, const U::AActor* viewer, const U::AActor* target)
{
    if (!available() || !world || !viewer || !target ||
        world != marker_world.Get() || viewer != marker_viewer.Get()) return false;
    const auto marker = std::ranges::find_if(markers, [target](const auto& row) { return row.pawn.Get() == target; });
    return marker != markers.end() && std::ranges::all_of(marker->parts, [world](const auto& part) {
        auto* actor = U::Cast<U::AActor>(part.Get());
        if (!actor_here(actor, world) || flag(actor, STR("bHidden")) != false || actor->GetActorEnableCollision())
            return false;
        auto* component = object_field(actor, STR("StaticMeshComponent"));
        return engine::live(object_field(component, STR("StaticMesh"))) &&
            flag(component, STR("bVisible")) == true && flag(component, STR("bHiddenInGame")) == false;
    });
}

void party::clear_revive_progress()
{
    if (!available()) return;
    stock_alert::remove(revive_progress.alert.Get());
    auto* bar = U::Cast<U::AActor>(revive_progress.bar.Get());
    if (actor_here(bar, U::Cast<U::UWorld>(revive_progress.world.Get()))) bar->K2_DestroyActor();
    revive_progress = {};
}

void party::show_revive_progress(U::UWorld* world, U::AActor* viewer, U::AActor* target, double progress)
{
    if (!available() || !actor_here(viewer, world) || !actor_here(target, world) || !(0. <= progress && progress <= 1.))
        return;
    const auto point = target->K2_GetActorLocation();
    const auto eye = viewer->K2_GetActorLocation();
    const double dx = eye.X() - point.X(), dy = eye.Y() - point.Y();
    const double length = std::hypot(dx, dy);
    if (!std::isfinite(length) || !std::isfinite(point.Z()) || length < 1.) return;
    constexpr double width = 55., height = 151., radians_to_degrees = 57.29577951308232;
    const double offset = width * (1. - progress) * .5;
    const U::FVector position{point.X() + offset * dy / length, point.Y() - offset * dx / length, point.Z() + height};
    const U::FVector scale{std::max(.01, progress * width / 100.), .035, .04};
    if (revive_progress.world.Get() != world || revive_progress.viewer.Get() != viewer ||
        revive_progress.target.Get() != target)
    {
        clear_revive_progress();
        revive_progress.world = world;
        revive_progress.viewer = viewer;
        revive_progress.target = target;
        revive_progress.alert = stock_alert::show(viewer, STR("Hold Interact to revive teammate."));
        auto* mesh = loaded_marker_asset(STR("/Engine/BasicShapes/Cube.Cube"), STR("/Script/Engine.StaticMesh"));
        auto* material = loaded_marker_asset(STR("/Game/Assets/Materials/M_Light_Yellow.M_Light_Yellow"),
            STR("/Script/Engine.MaterialInterface"));
        if (mesh) revive_progress.bar = spawn_marker(world, position, mesh, material, scale);
    }
    auto* bar = U::Cast<U::AActor>(revive_progress.bar.Get());
    if (!actor_here(bar, world)) return;
    U::FHitResult hit{};
    bar->K2_SetActorLocation(position, false, hit, true);
    bar->K2_SetActorRotation({0., std::atan2(dx, -dy) * radians_to_degrees, 0.}, true);
    bar->SetActorScale3D(scale);
    bar->SetActorHiddenInGame(false);
}

void party::observe_markers(const session::Snapshot& seat, std::span<U::AActor* const> admitted, std::string_view guest_visit)
{
    if (!available() || seat.pawns.empty()) return;
    auto* local = seat.pawns.front().actor;
    if (marker_world.Get() != seat.world || marker_viewer.Get() != local)
    {
        clear_markers();
        marker_world = seat.world;
        marker_viewer = local;
    }
    const auto now = MarkerClock::now();
    std::array<U::AActor*, marker_limit> targets{};
    std::array<std::uint64_t, marker_limit> injuries{};
    std::size_t count{};
    if (guest_visit.empty())
    {
        for (auto* pawn : admitted)
            if (pawn != local && downed(seat.world, pawn) && count < targets.size()) targets[count++] = pawn;
    }
    else if (guest_markers.world.Get() == seat.world && guest_markers.pawn.Get() == local &&
        guest_markers.driver.Get() == seat.driver && guest_markers.visit == guest_visit &&
        now < guest_markers.expires && guest_markers.count)
    {
        for (const auto casualty : std::span{guest_markers.players}.first(guest_markers.count))
        {
            U::AActor* match{};
            for (const auto& pawn : seat.pawns)
            {
                if (silverfish::native_stock_footsteps::player_id(seat.world, pawn.actor) != casualty.player) continue;
                if (match) { match = nullptr; break; }
                match = pawn.actor;
            }
            if (match && match != local)
            {
                injuries[count] = casualty.injury;
                targets[count++] = match;
            }
        }
    }
    const auto visible = std::span{targets}.first(count);
    for (auto& marker : markers)
        if (std::ranges::find(visible, marker.pawn.Get()) == visible.end())
        {
            remove_marker_parts(marker);
            marker = {};
        }
    for (std::size_t index = 0; index < visible.size(); ++index)
    {
        auto* pawn = visible[index];
        if (!actor_here(pawn, seat.world)) continue;
        auto marker = std::ranges::find_if(markers, [pawn](const auto& row) { return row.pawn.Get() == pawn; });
        if (marker == markers.end())
            marker = std::ranges::find_if(markers, [](const auto& row) { return !row.pawn.Get(); });
        if (marker == markers.end()) continue;
        marker->pawn = pawn;
        marker->injury = injuries[index];
        update_marker(*marker, seat.world, pawn, now);
    }
}

void party::maintain(U::UWorld* world, std::span<U::AActor* const> admitted)
{
    if (!available()) return;
    for (auto& bound : bindings)
    {
        if (!bound) continue;
        auto* pawn = U::Cast<U::AActor>(bound->pawn.Get());
        if (bound->world.Get() != world || std::ranges::find(admitted, pawn) == admitted.end() || !session_still_owned(*bound))
            discard(bound);
    }
}

void party::clear(U::UWorld* world)
{
    if (!available()) return;
    for (auto& bound : bindings)
        if (bound && (!world || bound->world.Get() == world)) discard(bound);
    if (!world || marker_world.Get() == world)
    {
        clear_markers();
        clear_revive_progress();
    }
    if (!world || guest_markers.world.Get() == world) guest_markers = {};
}

void party::uninstall_hooks()
{
    clear();
    installed = false;
    for (auto& callback : callbacks)
    {
        if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
        callback = Hook::ERROR_ID;
    }
}
