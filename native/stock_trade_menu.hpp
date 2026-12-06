#pragma once

#include "weather_reflection.hpp"

namespace silverfish::stock_trade_menu
{
    namespace reflect = weather_reflection;
    namespace U = RC::Unreal;

    inline constexpr auto shop_screen = STR("/Game/Classes/GUI/New/ShopScreen.ShopScreen_C");
    inline constexpr auto busy_message = STR("This trader is busy with another player.");

    [[nodiscard]] inline bool occupied(U::UObject* controller, U::UObject* stock,
        const U::TCHAR* screen_class, const U::TCHAR* owner_field)
    {
        if (!reflect::live(controller) || !reflect::live(stock)) return true;
        auto* menus = reflect::member<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = menus ? U::CastField<U::FObjectProperty>(menus->GetInner()) : nullptr;
        if (!entry) return true;
        U::FScriptArrayHelper stack(menus, menus->ContainerPtrToValuePtr<void>(controller));
        if (stack.Num() < 0 || stack.Num() > 16) return true;

        // If the stock widget class is unloaded, no instance of it is in the stack.
        auto* screen = reflect::find<U::UClass>(screen_class);
        if (!screen) return false;
        for (int index = 0; index < stack.Num(); ++index)
        {
            auto* menu = entry->GetObjectPropertyValue(stack.GetRawPtr(index));
            if (reflect::live(menu) && menu->GetClassPrivate()->IsChildOf(screen) &&
                reflect::object_field(menu, owner_field) == stock)
                return true;
        }
        return false;
    }
}
