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

    enum class Menu { free, blocked, escaped };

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
        return rf::exact(top, screen) && top->GetWorld() == controller->GetWorld() &&
            rf::read_bool(top, STR("/Script/UMG.Widget:IsInViewport")) == true ? Menu::escaped : Menu::blocked;
    }

    inline std::string_view show(U::UObject* controller)
    {
        const auto current = state(controller);
        if (current == Menu::escaped) return {};
        if (current != Menu::free) return "escape_menu_busy";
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
