#pragma once

#include "weather_reflection.hpp"
#include <string_view>

// Ending_Controler_BP opens the widget only on player zero. Mirror that
// presentation after the host's stock checks succeed. Never run another
// inventory check, pay a second time, press Continue or clear a save here.
namespace silverfish::campaign_escape
{
    namespace U = RC::Unreal;
    namespace rf = weather_reflection;
    constexpr auto screen = STR("/Game/Classes/GUI/Ending_EscapeZone_Screen_Widget.Ending_EscapeZone_Screen_Widget_C");

    enum class Menu { free, blocked, escaped, boatman };

    inline Menu state(U::UObject* controller)
    {
        auto* stack = rf::member<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = stack ? U::CastField<U::FObjectProperty>(stack->GetInner()) : nullptr;
        if (!entry || entry->GetPropertyClass().Get() != rf::find<U::UClass>(STR("/Script/UMG.UserWidget")))
            return Menu::blocked;
        U::FScriptArrayHelper rows(stack, stack->ContainerPtrToValuePtr<void>(controller));
        if (!rows.Num()) return Menu::free;
        if (rows.Num() < 0 || rows.Num() > 16) return Menu::blocked;
        auto* top = entry->GetObjectPropertyValue(rows.GetRawPtr(rows.Num() - 1));
        if (!rf::live(top) || top->GetWorld() != controller->GetWorld() ||
            rf::read_bool(top, STR("/Script/UMG.Widget:IsInViewport")) != true) return Menu::blocked;
        if (rf::exact(top, screen)) return Menu::escaped;
        if (rows.Num() != 1 || !rf::exact(top, STR("/Game/Classes/GUI/Dialogue_Widget.Dialogue_Widget_C")))
            return Menu::blocked;
        auto* speaker = rf::object_field(top, STR("Speaking_NPC"));
        if (!rf::exact(speaker, STR("/Game/Classes/NPCs/NPC_Characters/NPC_BoatMan.NPC_BoatMan_C")) ||
            speaker->GetWorld() != controller->GetWorld()) return Menu::blocked;
        rf::Call owner{top, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, 8};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.PlayerController"), true)) return Menu::blocked;
        owner.invoke(top);
        return owner.output(0) == controller ? Menu::boatman : Menu::blocked;
    }

    inline std::string_view show(U::UObject* controller)
    {
        const auto current = state(controller);
        if (current == Menu::escaped) return {};
        // Rejoining on the dock can start the guest's introductory conversation
        // while the host is already leaving. Only retire that exact top-level
        // dialogue, via the controller, after the host has reached the ending.
        if (current == Menu::boatman)
        {
            auto* close = rf::find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"));
            auto* result = close ? rf::field<U::FBoolProperty>(close, STR("Success")) : nullptr;
            if (!result || close->GetOuterPrivate() != controller->GetClassPrivate() ||
                close->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static) ||
                close->GetNumParms() != 1 || close->GetParmsSize() != 1 || close->GetReturnProperty() ||
                result->GetOffset_Internal() || !result->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm))
                return "escape_menu_schema";
            bool success{};
            controller->ProcessEvent(close, &success);
            if (state(controller) != Menu::free) return "escape_menu_busy";
        }
        else if (current != Menu::free) return "escape_menu_busy";
        auto* widget = rf::find<U::UClass>(STR("/Script/UMG.UserWidget"));
        auto* type = rf::find<U::UClass>(screen);
        auto* fn = rf::find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:OpenMenu"));
        auto* input = fn ? rf::field<U::FClassProperty>(fn, STR("MenuClass")) : nullptr;
        auto* output = fn ? rf::field<U::FObjectProperty>(fn, STR("CreatedMenu")) : nullptr;
        if (!widget || !type || !type->IsChildOf(widget) || !fn || fn->GetOuterPrivate() != controller->GetClassPrivate() ||
            fn->GetNumParms() != 2 || fn->GetParmsSize() != 2 * sizeof(void*) || fn->GetReturnProperty() ||
            !input || input->GetMetaClass().Get() != widget || input->GetOffset_Internal() ||
            !input->HasAnyPropertyFlags(U::CPF_Parm) || input->HasAnyPropertyFlags(U::CPF_OutParm) ||
            !output || output->GetPropertyClass().Get() != widget || output->GetOffset_Internal() != sizeof(void*) ||
            !output->HasAnyPropertyFlags(U::CPF_OutParm)) return "escape_menu_schema";
        std::array<U::UObject*, 2> args{type, nullptr};
        controller->ProcessEvent(fn, args.data());
        if (!rf::exact(args[1], screen) || state(controller) != Menu::escaped) return "escape_menu_pending";
        return {};
    }
}
