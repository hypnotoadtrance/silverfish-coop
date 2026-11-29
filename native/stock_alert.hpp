#pragma once

#include "weather_reflection.hpp"

#include <Unreal/FText.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>

namespace silverfish::stock_alert
{
    namespace reflect = weather_reflection;
    namespace U = RC::Unreal;
    inline constexpr auto alert = STR("/Game/Classes/GUI/SubWidgets/Allert_Widget.Allert_Widget_C");
    inline constexpr auto widget = STR("/Script/UMG.UserWidget");
    inline constexpr auto player_controller = STR("/Script/Engine.PlayerController");

    inline bool visible(U::UObject* popup)
    {
        return reflect::exact(popup, alert) &&
            reflect::read_bool(popup, STR("/Script/UMG.Widget:IsInViewport")) == true;
    }

    inline void remove(U::UObject* popup)
    {
        if (visible(popup)) reflect::invoke_empty(popup, STR("/Script/UMG.Widget:RemoveFromParent"));
    }

    inline U::UClass* resolve()
    {
        if (auto* type = reflect::find<U::UClass>(alert)) return type;
        constexpr auto asset_path = STR("/Game/Classes/GUI/SubWidgets/Allert_Widget.Allert_Widget");
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!reflect::exact(registry, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        auto asset = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(
            U::FName{asset_path, U::FNAME_Add});
        if (!asset.PackageName().IsNone()) U::UAssetRegistryHelpers::GetAsset(asset);
        return reflect::find<U::UClass>(alert);
    }

    inline U::UObject* show(U::UObject* pawn, const U::TCHAR* content)
    {
        if (!U::IsInGameThreadRaw() || !reflect::live(pawn) || !content) return nullptr;
        auto* controller = reflect::object_field(pawn, STR("Controller"));
        auto* controller_type = reflect::find<U::UClass>(player_controller);
        auto* widget_type = reflect::find<U::UClass>(widget);
        if (!reflect::live(controller) || !controller_type || !controller->IsA(controller_type) ||
            reflect::object_field(controller, STR("Pawn")) != pawn || !widget_type) return nullptr;
        auto* type = resolve();
        if (!type || !type->IsChildOf(widget_type)) return nullptr;

        auto* library = reflect::find(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        reflect::Call create{library, STR("/Script/UMG.WidgetBlueprintLibrary:Create"), 4, 4 * sizeof(void*), true};
        auto* kind = create.param<U::FClassProperty>(STR("WidgetType"), sizeof(void*), sizeof(void*));
        if (!kind || kind->GetMetaClass().Get() != widget_type ||
            !create.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !create.object(STR("OwningPlayer"), 2 * sizeof(void*), player_controller) ||
            !create.object(STR("ReturnValue"), 3 * sizeof(void*), widget, true)) return nullptr;
        create.copy_at(0, pawn);
        create.copy_at(sizeof(void*), type);
        create.copy_at(2 * sizeof(void*), controller);
        create.invoke(library);
        auto* popup = create.output(3 * sizeof(void*));
        if (!reflect::exact(popup, alert)) return nullptr;
        reflect::Call owning{popup, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
        if (!owning.object(STR("ReturnValue"), 0, player_controller, true)) return nullptr;
        owning.invoke(popup);
        if (owning.output(0) != controller) return nullptr;

        reflect::Call viewport{popup, STR("/Script/UMG.UserWidget:AddToViewport"), 1, sizeof(std::int32_t)};
        auto* message = reflect::member<U::FTextProperty>(popup, STR("Messaage"));
        const auto size = U::FText::StaticSize();
        if (!message || size <= 0 || size > U::FText::MaxStorageSize || message->GetSize() != size ||
            !viewport.param<U::FIntProperty>(STR("ZOrder"), 0, sizeof(std::int32_t))) return nullptr;
        alignas(std::max_align_t) std::array<std::byte, U::FText::MaxStorageSize> input{};
        const U::FText value{content};
        value.CopyBorrowedTo(input.data());
        message->CopyCompleteValue(message->ContainerPtrToValuePtr<void>(popup), input.data());
        viewport.copy_at(0, std::int32_t{9999});
        viewport.invoke(popup);
        return visible(popup) ? popup : nullptr;
    }
}
