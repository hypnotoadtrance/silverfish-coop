#include "title_surface.hpp"
#include "session_exit_input.hpp"
#include "resident_avatar_view.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FHitResult.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>
#include <Unreal/AActor.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace title = silverfish::native_title_entry;
    namespace surface = silverfish::native_title_surface;
    using Clock = std::chrono::steady_clock;

    constexpr auto wrapper_class = STR("/Game/Classes/GUI/SubWidgets/SimpleText_01_Widget.SimpleText_01_Widget_C");
    constexpr auto wrapper_asset = STR("/Game/Classes/GUI/SubWidgets/SimpleText_01_Widget.SimpleText_01_Widget");
    constexpr auto button_class = STR("/Game/Classes/GUI/SubWidgets/Button_Default_Widget.Button_Default_Widget_C");
    constexpr auto travel_cover_class = STR("/Game/Classes/GUI/FadeToBlack_Widget.FadeToBlack_Widget_C");
    constexpr auto travel_cover_asset = STR("/Game/Classes/GUI/FadeToBlack_Widget.FadeToBlack_Widget");
    constexpr auto travel_sound = STR("/Game/Assets/Sounds/UI_Sounds/sw_UI_GameStart.sw_UI_GameStart");
    constexpr auto press_name = STR("BndEvt__Button_Default_Widget_Button_63_K2Node_ComponentBoundEvent_0_OnButtonPressedEvent__DelegateSignature");
    constexpr auto tree_class = STR("/Script/UMG.WidgetTree");
    constexpr auto canvas_class = STR("/Script/UMG.CanvasPanel");
    constexpr auto canvas_slot = STR("/Script/UMG.CanvasPanelSlot");
    constexpr auto vertical_class = STR("/Script/UMG.VerticalBox");
    constexpr auto vertical_slot = STR("/Script/UMG.VerticalBoxSlot");
    constexpr auto text_class = STR("/Script/UMG.TextBlock");
    constexpr auto image_class = STR("/Script/UMG.Image");
    constexpr auto texture_class = STR("/Script/Engine.Texture2D");
    constexpr auto editable_class = STR("/Script/UMG.EditableTextBox");
    constexpr auto inner_button_class = STR("/Script/UMG.Button");
    constexpr auto widget_class = STR("/Script/UMG.Widget");
    constexpr auto user_widget_class = STR("/Script/UMG.UserWidget");
    constexpr auto controller_class = STR("/Script/Engine.PlayerController");
    constexpr auto object_class = STR("/Script/CoreUObject.Object");
    constexpr auto vector_struct = STR("/Script/CoreUObject.Vector2D");
    constexpr auto font_struct = STR("/Script/SlateCore.SlateFontInfo");
    constexpr auto slate_color = STR("/Script/SlateCore.SlateColor");
    constexpr auto editable_style = STR("/Script/SlateCore.EditableTextBoxStyle");
    constexpr auto text_style = STR("/Script/SlateCore.TextBlockStyle");
    constexpr auto linear_color = STR("/Script/CoreUObject.LinearColor");
    constexpr auto border_class = STR("/Script/UMG.Border");
    constexpr auto visibility_enum = STR("/Script/UMG.ESlateVisibility");
    constexpr auto direction_enum = STR("/Script/SlateCore.EUINavigation");
    constexpr auto navigation_rule_enum = STR("/Script/SlateCore.EUINavigationRule");
    constexpr auto navigation_class = STR("/Script/UMG.WidgetNavigation");
    constexpr auto navigation_data = STR("/Script/UMG.WidgetNavigationData");
    constexpr std::array direction_fields{STR("Left"), STR("Right"), STR("Up"), STR("Down"), STR("Next"), STR("Previous")};
    constexpr std::uint8_t explicit_navigation = 1, stop_navigation = 3;

    enum class Visibility : std::uint8_t { visible, collapsed, hidden, hit_test_invisible, self_hit_test_invisible };
    constexpr double content_width = 318, padding = 20, row_height = 40, row_gap = 8;
    constexpr double avatar_size = 30, avatar_column = avatar_size + row_gap;
    constexpr double field_caption_height = 24, field_row_height = field_caption_height + row_height + row_gap;
    constexpr std::size_t max_rows = 16;
    constexpr std::size_t max_field_bytes = 32768;

    bool live(U::UObject* object)
    {
        constexpr auto off = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(off) && !object->IsUnreachable();
    }

    template<typename T = U::UObject>
    T* find(const U::TCHAR* path)
    {
        if (!U::UnrealInitializer::ShouldUseHashTables()) return nullptr;
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() && object->GetClassPrivate()->GetPathName() == path;
    }

    template<class T>
    T* load_cooked(const U::TCHAR* path, const U::TCHAR* asset_path, std::string_view& failure)
    {
        if (auto* existing = find<T>(path)) return existing;
        // Resolve the authored object through the game's cooked asset registry.
        auto* registry_object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        auto* registry_class = find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
        auto* registry_default = find(STR("/Script/AssetRegistry.Default__AssetRegistryImpl"));
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!registry_object || !registry_class || registry_object->GetClassPrivate() != registry_class ||
            (!live(registry_object) && !(registry_object == registry_default && !registry_object->IsUnreachable() &&
                registry_object->HasAnyFlags(U::RF_ClassDefaultObject) &&
                !registry_object->HasAnyFlags(destroyed))))
        {
            failure = "wrapper_asset_registry";
            return nullptr;
        }
        auto* registry = static_cast<U::UAssetRegistry*>(registry_object);
        auto asset = registry->GetAssetByObjectPath(U::FName{path, U::FNAME_Add});
        if (asset.PackageName().IsNone() && asset_path != path)
            asset = registry->GetAssetByObjectPath(U::FName{asset_path, U::FNAME_Add});
        if (asset.PackageName().IsNone())
        {
            failure = "wrapper_asset_lookup";
            return nullptr;
        }
        U::UAssetRegistryHelpers::GetAsset(asset);
        auto* loaded = find<T>(path);
        if (!loaded) failure = "wrapper_class_load";
        return loaded;
    }

    U::UClass* load_wrapper(std::string_view& failure)
    {
        return load_cooked<U::UClass>(wrapper_class, wrapper_asset, failure);
    }

    template<typename T>
    T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool function_shape(U::UFunction* function, int count, std::size_t minimum, std::size_t maximum, bool native = true)
    {
        return live(function) && function->GetNumParms() == count && function->GetParmsSize() >= minimum &&
            function->GetParmsSize() <= maximum && !function->HasAnyFunctionFlags(U::FUNC_Net) &&
            function->HasAnyFunctionFlags(U::FUNC_Native) == native;
    }

    template<typename Property>
    Property* input(U::UFunction* function, const U::TCHAR* name, std::size_t offset, std::size_t size)
    {
        auto* property = field<Property>(function, name);
        return property && property->GetSize() == size && property->GetOffset_Internal() == offset &&
            property->HasAnyPropertyFlags(U::CPF_Parm) && !property->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            (!property->HasAnyPropertyFlags(U::CPF_OutParm) || property->HasAllPropertyFlags(U::CPF_ConstParm | U::CPF_ReferenceParm))
            ? property : nullptr;
    }

    template<typename Property>
    Property* output(U::UFunction* function, std::size_t offset, std::size_t size)
    {
        auto* property = function ? U::CastField<Property>(function->GetReturnProperty()) : nullptr;
        return property && property->GetArrayDim() == 1 && property->GetSize() == size &&
            property->GetOffset_Internal() == offset && property->HasAllPropertyFlags(U::CPF_Parm | U::CPF_ReturnParm)
            ? property : nullptr;
    }

    U::UFunction* native_function(U::UObject* receiver, const U::TCHAR* path)
    {
        auto* function = find<U::UFunction>(path);
        auto* owner = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
        return live(receiver) && owner && receiver->IsA(owner) ? function : nullptr;
    }

    bool struct_type(U::FStructProperty* property, const U::TCHAR* path)
    {
        const auto* type = property ? property->GetStruct().Get() : nullptr;
        return type && type->GetPathName() == path;
    }

    struct Vec { double x{}, y{}; };
    struct Color { float r, g, b, a; };

    template<typename Property, typename Value>
    bool scalar_set(U::UObject* widget, const U::TCHAR* path, const U::TCHAR* name, Value value)
    {
        auto* function = native_function(widget, path);
        if (!function_shape(function, 1, sizeof(Value), sizeof(Value)) || function->GetReturnProperty() ||
            !input<Property>(function, name, 0, sizeof(Value))) return false;
        widget->ProcessEvent(function, &value);
        return true;
    }

    template<typename Value>
    bool plain_struct_set(U::UObject* widget, const U::TCHAR* path, const U::TCHAR* name,
                          const U::TCHAR* type, Value value)
    {
        auto* function = native_function(widget, path);
        if (!function_shape(function, 1, sizeof(Value), sizeof(Value)) || function->GetReturnProperty() ||
            !struct_type(input<U::FStructProperty>(function, name, 0, sizeof(Value)), type)) return false;
        widget->ProcessEvent(function, &value);
        return true;
    }

    bool no_args(U::UObject* widget, const U::TCHAR* path)
    {
        auto* function = native_function(widget, path);
        if (!function_shape(function, 0, 0, 0) || function->GetReturnProperty()) return false;
        widget->ProcessEvent(function, nullptr);
        return true;
    }

    std::optional<bool> widget_bit(U::UObject* widget, const U::TCHAR* path)
    {
        auto* function = native_function(widget, path);
        auto* result = output<U::FBoolProperty>(function, 0, 1);
        if (!function_shape(function, 1, 1, 1) || !result) return {};
        std::uint8_t data{};
        widget->ProcessEvent(function, &data);
        return result->GetPropertyValueInContainer(&data);
    }

    U::UObject* widget_object(U::UObject* widget, const U::TCHAR* path, const U::TCHAR* result_class)
    {
        auto* function = native_function(widget, path);
        auto* result = output<U::FObjectProperty>(function, 0, sizeof(void*));
        if (!function_shape(function, 1, sizeof(void*), sizeof(void*)) || !result ||
            result->GetPropertyClass().Get() != find<U::UClass>(result_class)) return nullptr;
        U::UObject* data{};
        widget->ProcessEvent(function, &data);
        return live(data) ? data : nullptr;
    }

    U::UObject* owning_player(U::UObject* widget)
    {
        return widget_object(widget, STR("/Script/UMG.Widget:GetOwningPlayer"), controller_class);
    }

    U::UObject* parent(U::UObject* widget)
    {
        return widget_object(widget, STR("/Script/UMG.Widget:GetParent"), STR("/Script/UMG.PanelWidget"));
    }

    bool byte_enum(U::FEnumProperty* property, const U::TCHAR* path)
    {
        const auto* type = property ? property->GetEnum().Get() : nullptr;
        return type && type->GetPathName() == path && property->GetUnderlyingProperty() &&
            property->GetUnderlyingProperty()->GetSize() == 1;
    }

    std::optional<Visibility> visibility(U::UObject* widget)
    {
        auto* function = native_function(widget, STR("/Script/UMG.Widget:GetVisibility"));
        if (!function_shape(function, 1, 1, 1) ||
            !byte_enum(output<U::FEnumProperty>(function, 0, 1), visibility_enum)) return {};
        auto result = std::numeric_limits<std::uint8_t>::max();
        widget->ProcessEvent(function, &result);
        if (result > static_cast<std::uint8_t>(Visibility::self_hit_test_invisible)) return {};
        return static_cast<Visibility>(result);
    }

    bool show(U::UObject* widget, Visibility value)
    {
        auto* function = native_function(widget, STR("/Script/UMG.Widget:SetVisibility"));
        if (!function_shape(function, 1, 1, 1) || function->GetReturnProperty() ||
            !byte_enum(input<U::FEnumProperty>(function, STR("InVisibility"), 0, 1), visibility_enum)) return false;
        widget->ProcessEvent(function, &value);
        return visibility(widget) == value;
    }

    U::UObject* create_widget(U::UObject* controller, U::UClass* type, std::string_view& failure,
                              U::UWorld* world = nullptr)
    {
        U::UObject* world_context = world ? static_cast<U::UObject*>(world) : controller;
        auto* library = find(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        auto* function = find<U::UFunction>(STR("/Script/UMG.WidgetBlueprintLibrary:Create"));
        auto* base = find<U::UClass>(user_widget_class);
        struct Args { U::UObject* world; U::UClass* type; U::UObject* controller; U::UObject* widget{}; };
        auto* context = input<U::FObjectProperty>(function, STR("WorldContextObject"), offsetof(Args, world), sizeof(void*));
        auto* kind = input<U::FClassProperty>(function, STR("WidgetType"), offsetof(Args, type), sizeof(void*));
        auto* owner = input<U::FObjectProperty>(function, STR("OwningPlayer"), offsetof(Args, controller), sizeof(void*));
        auto* result = output<U::FObjectProperty>(function, offsetof(Args, widget), sizeof(void*));
        if (!live(world_context) || (controller && !live(controller)) || !live(type) || !base || !type->IsChildOf(base) || !library ||
            !library->HasAnyFlags(U::RF_ClassDefaultObject) || !function_shape(function, 4, sizeof(Args), sizeof(Args)) ||
            function->GetOuterPrivate() != library->GetClassPrivate() || !function->HasAnyFunctionFlags(U::FUNC_Static) ||
            !context || context->GetPropertyClass().Get() != find<U::UClass>(object_class) ||
            !kind || kind->GetMetaClass().Get() != base || !owner || owner->GetPropertyClass().Get() != find<U::UClass>(controller_class) ||
            !result || result->GetPropertyClass().Get() != base)
        {
            failure = "create_widget_signature";
            return nullptr;
        }
        Args args{world_context, type, controller};
        library->ProcessEvent(function, &args);
        if (live(args.widget) && args.widget->GetClassPrivate() == type &&
            (controller ? owning_player(args.widget) == controller : args.widget->GetWorld() == world)) return args.widget;
        failure = "create_widget_owner";
        return nullptr;
    }

    U::UObject* root(U::UObject* widget)
    {
        auto* tree = object(widget, STR("WidgetTree"));
        auto* value = exact(tree, tree_class) ? object(tree, STR("RootWidget")) : nullptr;
        return live(value) && value->GetOuterPrivate() == tree ? value : nullptr;
    }

    U::UObject* construct_child(U::UObject* tree, const U::TCHAR* path)
    {
        auto* type = find<U::UClass>(path);
        if (!type || !exact(tree, tree_class)) return nullptr;
        auto* widget = U::UObjectGlobals::StaticConstructObject(U::FStaticConstructObjectParameters{type, tree});
        return exact(widget, path) && widget->GetOuterPrivate() == tree ? widget : nullptr;
    }

    U::UObject* attach(U::UObject* panel, U::UObject* widget)
    {
        const bool canvas = exact(panel, canvas_class);
        if ((!canvas && !exact(panel, vertical_class)) || !live(widget) || parent(widget)) return nullptr;
        auto* function = native_function(panel, canvas ? STR("/Script/UMG.CanvasPanel:AddChildToCanvas")
                                                        : STR("/Script/UMG.VerticalBox:AddChildToVerticalBox"));
        const auto* slot_class = canvas ? canvas_slot : vertical_slot;
        struct Args { U::UObject* child; U::UObject* slot{}; };
        auto* child = input<U::FObjectProperty>(function, STR("Content"), offsetof(Args, child), sizeof(void*));
        auto* result = output<U::FObjectProperty>(function, offsetof(Args, slot), sizeof(void*));
        if (!function_shape(function, 2, sizeof(Args), sizeof(Args)) || !child || !result ||
            child->GetPropertyClass().Get() != find<U::UClass>(widget_class) ||
            result->GetPropertyClass().Get() != find<U::UClass>(slot_class)) return nullptr;
        Args args{widget};
        panel->ProcessEvent(function, &args);
        return exact(args.slot, slot_class) && args.slot->GetOuterPrivate() == panel && parent(widget) == panel
            ? args.slot : nullptr;
    }

    bool place(U::UObject* slot, Vec position, Vec size, std::int32_t z)
    {
        return plain_struct_set(slot, STR("/Script/UMG.CanvasPanelSlot:SetPosition"), STR("InPosition"), vector_struct, position) &&
            plain_struct_set(slot, STR("/Script/UMG.CanvasPanelSlot:SetSize"), STR("InSize"), vector_struct, size) &&
            scalar_set<U::FIntProperty>(slot, STR("/Script/UMG.CanvasPanelSlot:SetZOrder"), STR("InZOrder"), z);
    }

    bool text(U::UObject* widget, U::UFunction* function, const U::TCHAR* argument, std::string_view value, bool native)
    {
        const auto size = U::FText::StaticSize();
        if (!live(widget) || size <= 0 || size > U::FText::MaxStorageSize ||
            !function_shape(function, 1, size, size, native) || function->GetReturnProperty() ||
            !input<U::FTextProperty>(function, argument, 0, size)) return false;
        const auto wide = value.empty() ? std::wstring{} : RC::to_wstring(value);
        const U::FText text{wide.c_str()};
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
        text.CopyBorrowedTo(data.data());
        widget->ProcessEvent(function, data.data());
        return true;
    }

    bool tint_style(U::UStruct* owner, void* data, const U::TCHAR* name, Color color);
    constexpr Color menu_amber{.74f, .34f, .032f, 1.f};
    constexpr Color menu_note{.89f, .61f, .27f, 1.f};

    bool copy_style(U::UObject* target, U::UObject* source, const U::TCHAR* property_name,
        const U::TCHAR* path, const U::TCHAR* argument, const U::TCHAR* type, std::optional<float> font_size = {},
        std::optional<Color> tint = {})
    {
        auto* from = field<U::FStructProperty>(source, property_name);
        auto* function = native_function(target, path);
        constexpr std::size_t capacity = 2048;
        const auto size = from ? from->GetSize() : 0;
        if (!size || size > capacity || !struct_type(from, type) ||
            !function_shape(function, 1, size, size) || function->GetReturnProperty()) return false;
        auto* to = input<U::FStructProperty>(function, argument, 0, size);
        if (!to || to->GetStruct().Get() != from->GetStruct().Get()) return false;
        auto* size_property = font_size ? field<U::FFloatProperty>(to->GetStruct().Get(), STR("Size")) : nullptr;
        if (font_size && !size_property) return false;
        alignas(std::max_align_t) std::array<std::byte, capacity> data{};
        to->InitializeValue_InContainer(data.data());
        auto release = [to](std::byte* value) { to->DestroyValue_InContainer(value); };
        const std::unique_ptr<std::byte, decltype(release)> cleanup{data.data(), release};
        to->CopyCompleteValue(data.data(), from->ContainerPtrToValuePtr<void>(source));
        if (font_size) *size_property->ContainerPtrToValuePtr<float>(data.data()) = *font_size;
        // Apply the accent to the copied text style only. Preserve the stock
        // color if a later build changes how Slate stores it.
        if (tint && struct_type(to, slate_color)) (void)tint_style(function, data.data(), argument, *tint);
        target->ProcessEvent(function, data.data());
        return true;
    }

    bool copy_vertical_layout(U::UObject* target, U::UObject* source)
    {
        if (!exact(target, vertical_slot) || !exact(source, vertical_slot)) return false;
        auto* horizontal = field<U::FByteProperty>(source, STR("HorizontalAlignment"));
        auto* vertical = field<U::FByteProperty>(source, STR("VerticalAlignment"));
        return horizontal && vertical &&
            copy_style(target, source, STR("Padding"), STR("/Script/UMG.VerticalBoxSlot:SetPadding"),
                       STR("InPadding"), STR("/Script/SlateCore.Margin")) &&
            copy_style(target, source, STR("Size"), STR("/Script/UMG.VerticalBoxSlot:SetSize"),
                       STR("InSize"), STR("/Script/UMG.SlateChildSize")) &&
            scalar_set<U::FByteProperty>(target, STR("/Script/UMG.VerticalBoxSlot:SetHorizontalAlignment"),
                STR("InHorizontalAlignment"), horizontal->GetPropertyValueInContainer(source)) &&
            scalar_set<U::FByteProperty>(target, STR("/Script/UMG.VerticalBoxSlot:SetVerticalAlignment"),
                STR("InVerticalAlignment"), vertical->GetPropertyValueInContainer(source));
    }

    void place_pause_action(U::UObject* panel, U::UObject* anchor, U::UObject* button)
    {
        if (anchor->GetFName().ToString() != STR("Button_SaveAndQuit")) return;
        auto* slots = field<U::FArrayProperty>(panel, STR("Slots"));
        auto* element = slots ? U::CastField<U::FObjectProperty>(slots->GetInner()) : nullptr;
        if (!element || element->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/UMG.PanelSlot"))) return;
        U::FScriptArrayHelper children{slots, slots->ContainerPtrToValuePtr<void>(panel)};
        if (children.Num() < 9 || children.Num() > 11) return;
        const auto at = [&](int distance) {
            return element->GetObjectPropertyValue(children.GetRawPtr(children.Num() - distance));
        };
        auto* report_slot = at(3);
        auto* version_slot = at(2);
        auto* button_slot = at(1);
        if (!exact(report_slot, vertical_slot) || !exact(version_slot, vertical_slot) ||
            !exact(button_slot, vertical_slot) || object(button_slot, STR("Content")) != button) return;
        auto* report = object(report_slot, STR("Content"));
        auto* version = object(version_slot, STR("Content"));
        if (!exact(report, button_class) || report->GetFName().ToString() != STR("Button_Continue_3") ||
            !exact(version, text_class) || version->GetFName().ToString() != STR("TextBlock") ||
            report->GetOuterPrivate() != anchor->GetOuterPrivate() || version->GetOuterPrivate() != anchor->GetOuterPrivate())
            return;

        // The hidden report button fills the space above the build number. Restore both
        // authored slots after the new action so the footer stays at the bottom.
        auto* anchor_slot = object(anchor, STR("Slot"));
        const bool footer_layout = copy_vertical_layout(button_slot, report_slot) &&
            copy_vertical_layout(button_slot, version_slot);
        const bool action_layout = copy_vertical_layout(button_slot, anchor_slot);
        if (!footer_layout || !action_layout) return;
        constexpr auto remove = STR("/Script/UMG.Widget:RemoveFromParent");
        if (!no_args(report, remove)) return;
        if (!no_args(version, remove))
        {
            copy_vertical_layout(attach(panel, report), report_slot);
            return;
        }
        copy_vertical_layout(attach(panel, report), report_slot);
        copy_vertical_layout(attach(panel, version), version_slot);
    }

    struct Seat
    {
        U::FWeakObjectPtr world, controller, viewport, menu, stock_root;

        bool matches(const title::Input& input, const title::Observation& seen) const
        {
            return world.Get() == input.world && controller.Get() == input.controller && viewport.Get() == seen.viewport &&
                menu.Get() == seen.menu && stock_root.Get() == root(seen.menu);
        }
    };

    U::UObject* import_profile_avatar(U::UObject* world, std::string_view hex)
    {
        constexpr std::string_view header = "89504e470d0a1a0a0000000d494844520000002000000020";
        const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        if (hex.size() <= header.size() || hex.size() > 8500 || hex.size() % 2 || !hex.starts_with(header) ||
            !std::ranges::all_of(hex, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            return nullptr;
        auto* library = find(STR("/Script/Engine.Default__KismetRenderingLibrary"));
        auto* function = find<U::UFunction>(STR("/Script/Engine.KismetRenderingLibrary:ImportBufferAsTexture2D"));
        constexpr auto buffer_offset = sizeof(void*);
        constexpr auto return_offset = buffer_offset + sizeof(U::FScriptArray);
        constexpr auto size = return_offset + sizeof(void*);
        auto* context = input<U::FObjectProperty>(function, STR("WorldContextObject"), 0, sizeof(void*));
        auto* buffer = input<U::FArrayProperty>(function, STR("Buffer"), buffer_offset, sizeof(U::FScriptArray));
        auto* element = buffer ? U::CastField<U::FByteProperty>(buffer->GetInner()) : nullptr;
        auto* result = output<U::FObjectProperty>(function, return_offset, sizeof(void*));
        if (!live(world) || !library || !library->HasAnyFlags(U::RF_ClassDefaultObject) ||
            !function_shape(function, 3, size, size) || function->GetOuterPrivate() != library->GetClassPrivate() ||
            !function->HasAnyFunctionFlags(U::FUNC_Static) || !context ||
            context->GetPropertyClass().Get() != find<U::UClass>(object_class) ||
            !element || element->GetSize() != 1 || !result || result->GetPropertyClass().Get() != find<U::UClass>(texture_class))
            return nullptr;

        alignas(std::max_align_t) std::array<std::byte, size> arguments{};
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(arguments.data()), world);
        buffer->InitializeValue_InContainer(arguments.data());
        auto* raw = buffer->ContainerPtrToValuePtr<void>(arguments.data());
        U::FScriptArrayHelper bytes{buffer, raw};
        bytes.AddValues(static_cast<int>(hex.size() / 2));
        for (int index = 0; index < bytes.Num(); ++index)
            *bytes.GetRawPtr(index) = static_cast<std::uint8_t>(digit(hex[2 * index]) * 16 + digit(hex[2 * index + 1]));
        library->ProcessEvent(function, arguments.data());
        auto* texture = result->GetObjectPropertyValue(result->ContainerPtrToValuePtr<void>(arguments.data()));
        buffer->DestroyValue(raw);
        return exact(texture, texture_class) ? texture : nullptr;
    }

    struct AvatarWidget
    {
        U::FWeakObjectPtr image, texture;
    };

    bool set_image_texture(U::UObject* image, U::UObject* texture)
    {
        if (!exact(image, image_class) || !exact(texture, texture_class)) return false;
        auto* function = native_function(image, STR("/Script/UMG.Image:SetBrushFromTexture"));
        struct Args { U::UObject* texture; std::uint8_t match_size{}; };
        auto* texture_property = input<U::FObjectProperty>(function, STR("Texture"), offsetof(Args, texture), sizeof(void*));
        auto* match = input<U::FBoolProperty>(function, STR("bMatchSize"), offsetof(Args, match_size), 1);
        if (!function_shape(function, 2, offsetof(Args, match_size) + 1, sizeof(Args)) ||
            function->GetReturnProperty() || !texture_property ||
            texture_property->GetPropertyClass().Get() != find<U::UClass>(texture_class) || !match) return false;
        Args args{texture};
        match->SetPropertyValueInContainer(&args, false);
        image->ProcessEvent(function, &args);
        return true;
    }

    AvatarWidget mount_avatar(U::UObject* world, U::UObject* tree, U::UObject* canvas, std::string_view hex,
                              double y, double height)
    {
        if (hex.empty()) return {};
        auto* image = construct_child(tree, image_class);
        if (!exact(image, image_class) || !show(image, Visibility::hit_test_invisible)) return {};
        auto* texture = import_profile_avatar(world, hex);
        if (!set_image_texture(image, texture)) return {};
        if (!place(attach(canvas, image), {padding, y + (height - avatar_size) / 2}, {avatar_size, avatar_size}, 1))
        {
            if (parent(image) == canvas) no_args(image, STR("/Script/UMG.Widget:RemoveFromParent"));
            return {};
        }
        return {image, texture};
    }

    struct Button
    {
        std::string key;
        U::FWeakObjectPtr widget, inner, panel;
        AvatarWidget avatar{};

        bool attached(U::UObject* controller) const
        {
            auto* control = widget.Get();
            return exact(control, button_class) && live(panel.Get()) && parent(control) == panel.Get() &&
                owning_player(control) == controller && object(control, STR("Button_63")) == inner.Get() &&
                exact(inner.Get(), inner_button_class);
        }

        bool enabled(U::UObject* controller) const
        {
            return attached(controller) && widget_bit(widget.Get(), STR("/Script/UMG.Widget:IsVisible")) == true &&
                widget_bit(widget.Get(), STR("/Script/UMG.Widget:GetIsEnabled")) == true &&
                widget_bit(inner.Get(), STR("/Script/UMG.Widget:IsVisible")) == true &&
                widget_bit(inner.Get(), STR("/Script/UMG.Widget:GetIsEnabled")) == true;
        }
    };

    struct Reference { U::UObject* button; U::UObject* inner; U::UObject* label; };

    std::optional<Reference> button_style(U::UObject* button)
    {
        auto* inner = object(button, STR("Button_63"));
        auto* label = object(button, STR("TextBlock_0"));
        if (!exact(button, button_class) || !exact(inner, inner_button_class) || !exact(label, text_class)) return {};
        return Reference{button, inner, label};
    }

    std::optional<Reference> stock_style(U::UObject* menu)
    {
        return button_style(object(menu, STR("Button_NewGame")));
    }

    bool button_text(U::UObject* widget, std::string_view label)
    {
        auto* update = widget->GetFunctionByNameInChain(U::FName{STR("UpdateText"), U::FNAME_Find});
        return update && update->GetOuterPrivate() == widget->GetClassPrivate() &&
            text(widget, update, STR("ButtonText"), label, false);
    }

    struct WrappedText
    {
        std::string text;
        std::size_t lines = 0;
    };

    WrappedText wrap_title_text(std::string_view rest, std::size_t line_bytes)
    {
        WrappedText result;
        while (!rest.empty())
        {
            const auto remaining = rest.find('\n');
            const auto line = rest.substr(0, remaining);
            auto count = std::min(line.size(), line_bytes);
            if (count < line.size())
            {
                if (const auto split = line.find_last_of(" -_.", count - 1);
                    split != rest.npos && (split >= line_bytes / 2 || (split != 0 && line[split] == ' ')))
                    count = split + (line[split] != ' ');
                while (count > 0 && (static_cast<unsigned char>(line[count]) & 0xc0) == 0x80) --count;
                if (!count) count = line_bytes;
            }
            if (result.lines++) result.text += '\n';
            result.text += line.substr(0, count);
            rest.remove_prefix(count);
            if (rest.starts_with('\n') || rest.starts_with(' ')) rest.remove_prefix(1);
        }
        return result;
    }

    struct ButtonLabel
    {
        std::string text;
        double height = row_height;
        float font_size = 22.f;
    };

    // Reserve both the hit box and the text width before Steam returns a portrait.
    bool has_portrait_column(const surface::Choice& choice)
    {
        return choice.key.starts_with("character-") || !choice.avatar.empty();
    }

    ButtonLabel format_button_label(const surface::Choice& choice)
    {
        const bool portrait_row = has_portrait_column(choice);
        const bool setting = choice.key == "network" || choice.key == "password-mode" || choice.key == "friendly-fire";
        if (choice.detail.empty() && choice.label.size() <= (portrait_row ? 16 : 20))
        {
            // Leave room for the stock button's left stripe and hover brush.
            const float size = setting || choice.label.size() > (portrait_row ? 14 : 16) ? 18.f : 22.f;
            return {std::string{choice.label}, row_height, size};
        }
        const std::size_t line_bytes = portrait_row ? 21 : 26;
        auto label = wrap_title_text(choice.label, line_bytes);
        if (!choice.detail.empty())
        {
            const auto detail = wrap_title_text(choice.detail, line_bytes);
            label.text += '\n';
            label.text += detail.text;
            label.lines += detail.lines;
        }
        return {std::move(label.text), std::max(row_height, 19.0 * label.lines + 18.0), 15.f};
    }

    std::optional<Button> mount_button(U::UObject* controller, U::UObject* panel, const Reference* reference,
        const surface::Choice& choice, const std::optional<double>& y, std::string_view& failure, double inset = 0.0,
        std::optional<float> font_size = {}, const ButtonLabel* formatted = nullptr)
    {
        auto* widget = create_widget(controller, find<U::UClass>(button_class), failure);
        if (!widget) return {};
        auto* inner = object(widget, STR("Button_63"));
        auto* label = object(widget, STR("TextBlock_0"));
        auto* focusable = field<U::FBoolProperty>(inner, STR("IsFocusable"));
        if (!exact(widget, button_class) || !exact(inner, inner_button_class) || !exact(label, text_class) || !focusable)
        {
            failure = "button_parts";
            return {};
        }
        if (!button_text(widget, formatted ? std::string_view{formatted->text} : choice.label))
        {
            failure = "button_update_text";
            return {};
        }
        focusable->SetPropertyValueInContainer(inner, true);
        auto* slot = attach(panel, widget);
        const auto reject = [&](std::string_view code) -> std::optional<Button> {
            failure = code;
            if (parent(widget) == panel) no_args(widget, STR("/Script/UMG.Widget:RemoveFromParent"));
            return {};
        };
        const auto height = formatted ? formatted->height : row_height;
        if (!slot || (y && !place(slot, {padding + inset, *y}, {content_width - inset, height}, 1)))
            return reject("button_slot");
        if (reference && !copy_style(inner, reference->inner, STR("WidgetStyle"), STR("/Script/UMG.Button:SetStyle"), STR("InStyle"),
                STR("/Script/SlateCore.ButtonStyle"))) return reject("button_style");
        if (reference && (!copy_style(inner, reference->inner, STR("BackgroundColor"), STR("/Script/UMG.Button:SetBackgroundColor"),
                STR("InBackgroundColor"), linear_color) ||
            !copy_style(inner, reference->inner, STR("ColorAndOpacity"), STR("/Script/UMG.Button:SetColorAndOpacity"),
                STR("InColorAndOpacity"), linear_color))) return reject("button_colors");
        if (!font_size && y) font_size = formatted ? formatted->font_size : 22.f;
        if (reference && (!copy_style(label, reference->label, STR("Font"), STR("/Script/UMG.TextBlock:SetFont"), STR("InFontInfo"), font_struct,
                font_size) ||
            !copy_style(label, reference->label, STR("ColorAndOpacity"), STR("/Script/UMG.TextBlock:SetColorAndOpacity"),
                STR("InColorAndOpacity"), slate_color))) return reject("button_label_style");
        // Only our title rows receive the menu palette. Tint the whole stock
        // button so its hover, focus and press brushes still work. Portraits
        // are siblings and keep their original colors.
        if (formatted)
            (void)plain_struct_set(widget, STR("/Script/UMG.UserWidget:SetColorAndOpacity"),
                STR("InColorAndOpacity"), linear_color, menu_amber);
        if (formatted && formatted->font_size < 22.f)
            (void)scalar_set<U::FEnumProperty>(widget, STR("/Script/UMG.Widget:SetClipping"), STR("InClipping"), std::uint8_t{1});
        if (!show(widget, Visibility::visible)) return reject("button_visibility");
        return Button{std::string{choice.key}, widget, inner, panel};
    }

    std::string_view label(U::UObject* tree, U::UObject* canvas, U::UObject* stock, std::string_view value,
                           float size, double y, double height, std::optional<Color> tint = {})
    {
        auto* widget = construct_child(tree, text_class);
        if (!widget) return "label_widget";
        if (!copy_style(widget, stock, STR("Font"), STR("/Script/UMG.TextBlock:SetFont"), STR("InFontInfo"), font_struct, size) ||
            !copy_style(widget, stock, STR("ColorAndOpacity"), STR("/Script/UMG.TextBlock:SetColorAndOpacity"),
                STR("InColorAndOpacity"), slate_color, {}, tint)) return "label_style";
        if (!text(widget, native_function(widget, STR("/Script/UMG.TextBlock:SetText")), STR("InText"), value, true)) return "label_text";
        if (!scalar_set<U::FBoolProperty>(widget, STR("/Script/UMG.TextBlock:SetAutoWrapText"), STR("InAutoTextWrap"), true) ||
            !show(widget, Visibility::hit_test_invisible)) return "label_layout";
        if (!place(attach(canvas, widget), {padding, y}, {content_width, height}, 1)) return "label_slot";
        return {};
    }

    bool tint_style(U::UStruct* owner, void* data, const U::TCHAR* name, Color color)
    {
        auto* property = field<U::FStructProperty>(owner, name);
        if (!struct_type(property, slate_color)) return false;
        auto* type = property->GetStruct().Get();
        auto* value = field<U::FStructProperty>(type, STR("SpecifiedColor"));
        auto* rule = field<U::FEnumProperty>(type, STR("ColorUseRule"));
        if (!struct_type(value, linear_color) || value->GetSize() != sizeof(Color) || !rule || rule->GetSize() != 1 ||
            !rule->GetEnum().Get() || rule->GetEnum().Get()->GetPathName() != STR("/Script/SlateCore.ESlateColorStylingMode"))
            return false;
        auto* storage = property->ContainerPtrToValuePtr<void>(data);
        value->CopyCompleteValue(value->ContainerPtrToValuePtr<void>(storage), &color);
        *rule->ContainerPtrToValuePtr<std::uint8_t>(storage) = 0; // UseColor_Specified.
        return true;
    }

    bool style_field(U::UObject* widget, U::UObject* stock_label)
    {
        auto* style = field<U::FStructProperty>(widget, STR("WidgetStyle"));
        if (!struct_type(style, editable_style)) return false;
        auto* style_type = style->GetStruct().Get();
        auto* content = field<U::FStructProperty>(style_type, STR("TextStyle"));
        if (!struct_type(content, text_style)) return false;
        auto* from_font = field<U::FStructProperty>(stock_label, STR("Font"));
        auto* to_font = field<U::FStructProperty>(content->GetStruct().Get(), STR("Font"));
        if (!struct_type(from_font, font_struct) || !struct_type(to_font, font_struct) ||
            from_font->GetStruct().Get() != to_font->GetStruct().Get() || from_font->GetSize() != to_font->GetSize()) return false;
        auto* size = field<U::FFloatProperty>(to_font->GetStruct().Get(), STR("Size"));
        if (!size) return false;

        auto* style_data = style->ContainerPtrToValuePtr<void>(widget);
        auto* content_data = content->ContainerPtrToValuePtr<void>(style_data);
        auto* font = to_font->ContainerPtrToValuePtr<void>(content_data);
        to_font->CopyCompleteValue(font, from_font->ContainerPtrToValuePtr<void>(stock_label));
        *size->ContainerPtrToValuePtr<float>(font) = 19.0f;
        constexpr Color amber{.66f, .43f, .20f, 1.0f};
        return tint_style(style_type, style_data, STR("BackgroundColor"), {.19f, .10f, .024f, 1.0f}) &&
            tint_style(style_type, style_data, STR("ForegroundColor"), amber) &&
            tint_style(style_type, style_data, STR("FocusedForegroundColor"), amber) &&
            plain_struct_set(widget, STR("/Script/UMG.EditableTextBox:SetForegroundColor"), STR("Color"), linear_color, amber);
    }

    struct Edit
    {
        std::string key;
        U::FWeakObjectPtr widget;
        bool password;
    };

    bool write_field(U::UObject* widget, std::string_view value)
    {
        auto* function = native_function(widget, STR("/Script/UMG.EditableTextBox:SetText"));
        return text(widget, function, STR("InText"), value, true);
    }

    std::optional<Edit> mount_field(U::UObject* tree, U::UObject* canvas, U::UObject* stock_label,
                                   const surface::Field& spec, double y, std::string_view& failure)
    {
        const auto reject = [&failure](std::string_view code) -> std::optional<Edit> { failure = code; return {}; };
        if (const auto reason = label(tree, canvas, stock_label, spec.label, 17, y, field_caption_height, menu_note); !reason.empty())
            return reject(reason);
        auto* widget = construct_child(tree, editable_class);
        if (!widget) return reject("editable_widget");
        auto* clear_focus = field<U::FBoolProperty>(widget, STR("ClearKeyboardFocusOnCommit"));
        auto* masking = field<U::FBoolProperty>(widget, STR("IsPassword"));
        if (!clear_focus || !masking || !style_field(widget, stock_label)) return reject("editable_style");
        clear_focus->SetPropertyValueInContainer(widget, false);
        if (!scalar_set<U::FBoolProperty>(widget, STR("/Script/UMG.EditableTextBox:SetIsReadOnly"), STR("bReadOnly"), false) ||
            !scalar_set<U::FBoolProperty>(widget, STR("/Script/UMG.EditableTextBox:SetIsPassword"), STR("bIsPassword"), spec.password) ||
            masking->GetPropertyValueInContainer(widget) != spec.password) return reject("editable_mode");
        if (!write_field(widget, spec.value)) return reject("editable_text");
        if (!show(widget, Visibility::visible) ||
            !place(attach(canvas, widget), {padding, y + field_caption_height}, {content_width, row_height}, 1))
            return reject("editable_slot");
        return Edit{std::string{spec.key}, widget, spec.password};
    }

    struct ViewportMetrics { bool qualified{}; std::optional<Vec> size; };

    ViewportMetrics viewport_size(U::UObject* controller)
    {
        struct Size { U::UObject* context; Vec result{}; };
        struct Scale { U::UObject* context; float result{}; };
        static U::FWeakObjectPtr layout_cache, size_cache, scale_cache;
        auto* layout = layout_cache.Get();
        auto* size = U::Cast<U::UFunction>(size_cache.Get());
        auto* scale = U::Cast<U::UFunction>(scale_cache.Get());
        if (!layout || !size || !scale)
        {
            layout = find(STR("/Script/UMG.Default__WidgetLayoutLibrary"));
            size = find<U::UFunction>(STR("/Script/UMG.WidgetLayoutLibrary:GetViewportSize"));
            scale = find<U::UFunction>(STR("/Script/UMG.WidgetLayoutLibrary:GetViewportScale"));
            const auto qualifies = [layout](U::UFunction* query, std::size_t extent, std::size_t aligned) {
                auto* context = input<U::FObjectProperty>(query, STR("WorldContextObject"), 0, sizeof(void*));
                return layout && layout->HasAnyFlags(U::RF_ClassDefaultObject) && function_shape(query, 2, extent, aligned) &&
                    query->GetOuterPrivate() == layout->GetClassPrivate() && query->HasAnyFunctionFlags(U::FUNC_Static) &&
                    context && context->GetPropertyClass().Get() == find<U::UClass>(object_class);
            };
            if (!qualifies(size, sizeof(Size), sizeof(Size)) || !qualifies(scale, offsetof(Scale, result) + sizeof(float), sizeof(Scale)) ||
                !struct_type(output<U::FStructProperty>(size, offsetof(Size, result), sizeof(Vec)), vector_struct) ||
                !output<U::FFloatProperty>(scale, offsetof(Scale, result), sizeof(float))) return {};
            layout_cache = layout;
            size_cache = size;
            scale_cache = scale;
        }
        Size metrics{controller};
        Scale dpi{controller};
        layout->ProcessEvent(size, &metrics);
        layout->ProcessEvent(scale, &dpi);
        if (!(metrics.result.x >= 1 && metrics.result.x <= 16384 && metrics.result.y >= 1 && metrics.result.y <= 16384 &&
            dpi.result >= .25f && dpi.result <= 8.0f)) return {true, {}};
        return {true, Vec{metrics.result.x / dpi.result, metrics.result.y / dpi.result}};
    }

    bool position_in_viewport(U::UObject* view, Vec position)
    {
        auto* function = native_function(view, STR("/Script/UMG.UserWidget:SetPositionInViewport"));
        struct Args { Vec position; bool remove_dpi{}; };
        if (!function_shape(function, 2, offsetof(Args, remove_dpi) + 1, sizeof(Args)) || function->GetReturnProperty() ||
            !struct_type(input<U::FStructProperty>(function, STR("Position"), 0, sizeof(Vec)), vector_struct) ||
            !input<U::FBoolProperty>(function, STR("bRemoveDPIScale"), offsetof(Args, remove_dpi), 1)) return false;
        Args args{position};
        view->ProcessEvent(function, &args);
        return true;
    }

    bool valid_text(std::string_view value, std::size_t maximum, bool multiline = false)
    {
        return value.size() <= maximum && std::ranges::none_of(value, [multiline](unsigned char c) {
            return (c < ' ' && !(multiline && c == '\n')) || c == 0x7f;
        });
    }

    bool field_text(std::string_view value)
    {
        return valid_text(value, max_field_bytes) && (value.empty() ||
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0) > 0);
    }

    std::optional<std::string> read_field(U::UObject* widget)
    {
        auto* function = native_function(widget, STR("/Script/UMG.EditableTextBox:GetText"));
        const auto size = U::FText::StaticSize();
        auto* result = size > 0 && size <= U::FText::MaxStorageSize ? output<U::FTextProperty>(function, 0, size) : nullptr;
        if (!result || !function_shape(function, 1, size, size)) return {};
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
        result->InitializeValue_InContainer(data.data());
        widget->ProcessEvent(function, data.data());
        const auto value = U::FText::StealFromBuffer(data.data());
        if (!value.GetTextData()) return std::string{};
        const auto output = value.ToFString();
        const auto length = output.Len();
        if (length == 0) return std::string{};
        if (length < 0 || static_cast<std::size_t>(length) > max_field_bytes) return {};
        const auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, *output, length, nullptr, 0, nullptr, nullptr);
        if (count <= 0 || static_cast<std::size_t>(count) > max_field_bytes) return {};
        std::string encoded(static_cast<std::size_t>(count), '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, *output, length, encoded.data(), count, nullptr, nullptr) != count ||
            !valid_text(encoded, max_field_bytes)) return {};
        return encoded;
    }

    bool fixture_flag(const wchar_t* flag)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(flag, value, 2) == 1 && value[0] == L'1';
    }

    bool ready_thread() { return U::IsInGameThreadRaw(); }

    bool set_focus(U::UObject* widget, U::UObject* controller)
    {
        auto* function = native_function(widget, STR("/Script/UMG.Widget:SetUserFocus"));
        auto* parameter = input<U::FObjectProperty>(function, STR("PlayerController"), 0, sizeof(void*));
        if (!function_shape(function, 1, sizeof(void*), sizeof(void*)) || function->GetReturnProperty() ||
            !parameter || parameter->GetPropertyClass().Get() != find<U::UClass>(controller_class)) return false;
        widget->ProcessEvent(function, &controller);
        return true;
    }

    bool has_focus(U::UObject* widget, U::UObject* controller,
                   const U::TCHAR* path = STR("/Script/UMG.Widget:HasUserFocus"))
    {
        auto* function = native_function(widget, path);
        struct Args { U::UObject* controller; std::uint8_t found{}; };
        auto* parameter = input<U::FObjectProperty>(function, STR("PlayerController"), 0, sizeof(void*));
        auto* result = output<U::FBoolProperty>(function, offsetof(Args, found), 1);
        if (!function_shape(function, 2, offsetof(Args, found) + 1, sizeof(Args)) || !result ||
            !parameter || parameter->GetPropertyClass().Get() != find<U::UClass>(controller_class)) return false;
        Args args{controller};
        widget->ProcessEvent(function, &args);
        return result->GetPropertyValueInContainer(&args);
    }

    std::array<U::UObject*, direction_fields.size()> navigation_targets(std::span<U::UObject* const> widgets, std::size_t row)
    {
        const auto size = widgets.size();
        return {nullptr, nullptr, row > 0 ? widgets[row - 1] : nullptr, row + 1 < size ? widgets[row + 1] : nullptr,
            widgets[(row + 1) % size], widgets[(row + size - 1) % size]};
    }

    void link_navigation(std::span<U::UObject* const> widgets)
    {
        if (widgets.empty() || !std::ranges::all_of(widgets, live)) return;
        struct Link { std::uint8_t direction; U::UObject* target; };
        struct Stop { std::uint8_t direction, rule; };
        auto* link = native_function(widgets.front(), STR("/Script/UMG.Widget:SetNavigationRuleExplicit"));
        auto* stop = native_function(widgets.front(), STR("/Script/UMG.Widget:SetNavigationRuleBase"));
        auto* base = find<U::UClass>(widget_class);
        const auto* target = input<U::FObjectProperty>(link, STR("InWidget"), offsetof(Link, target), sizeof(void*));
        if (!base || !function_shape(link, 2, sizeof(Link), sizeof(Link)) ||
            !function_shape(stop, 2, sizeof(Stop), sizeof(Stop)) ||
            link->GetOuterPrivate() != base || stop->GetOuterPrivate() != base ||
            link->HasAnyFunctionFlags(U::FUNC_Static) || stop->HasAnyFunctionFlags(U::FUNC_Static) ||
            link->GetReturnProperty() || stop->GetReturnProperty() || !target || target->GetPropertyClass().Get() != base ||
            !byte_enum(input<U::FEnumProperty>(link, STR("Direction"), offsetof(Link, direction), 1), direction_enum) ||
            !byte_enum(input<U::FEnumProperty>(stop, STR("Direction"), offsetof(Stop, direction), 1), direction_enum) ||
            !byte_enum(input<U::FEnumProperty>(stop, STR("Rule"), offsetof(Stop, rule), 1), navigation_rule_enum)) return;

        for (std::size_t row = 0; row < widgets.size(); ++row)
        {
            const auto targets = navigation_targets(widgets, row);
            for (std::uint8_t direction = 0; direction < targets.size(); ++direction)
                if (auto* next = targets[direction])
                {
                    Link args{direction, next};
                    widgets[row]->ProcessEvent(link, &args);
                }
                else
                {
                    Stop args{direction, stop_navigation};
                    widgets[row]->ProcessEvent(stop, &args);
                }
        }
    }

    U::UFunction* pressed_function(U::UObject* widget)
    {
        const U::FName name{press_name, U::FNAME_Find};
        auto* function = exact(widget, button_class) && !name.IsNone() ? widget->GetFunctionByNameInChain(name) : nullptr;
        return function_shape(function, 0, 0, 0, false) && !function->GetReturnProperty() &&
            function->GetOuterPrivate() == widget->GetClassPrivate() ? function : nullptr;
    }

    bool broadcast_pressed(U::UObject* widget, U::UObject* inner)
    {
        const auto* callback = pressed_function(widget);
        auto* property = field<U::FMulticastInlineDelegateProperty>(inner, STR("OnPressed"));
        auto* signature = find<U::UFunction>(STR("/Script/UMG.OnButtonPressedEvent__DelegateSignature"));
        if (!callback || !function_shape(signature, 0, 0, 0, false) || signature->GetReturnProperty() ||
            !property || property->GetSignatureFunction().Get() != signature || property->GetSize() != sizeof(U::FMulticastScriptDelegate))
            return false;
        const auto* delegate = property->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(inner);
        if (delegate->Num() != 1 || !delegate->Contains(widget, U::FName{press_name, U::FNAME_Find})) return false;
        delegate->ProcessMulticastDelegate<U::UObject>(nullptr);
        return true;
    }

    bool cover(U::UObject* widget, Color color)
    {
        return plain_struct_set(widget, STR("/Script/UMG.Border:SetBrushColor"), STR("InBrushColor"), linear_color, color) &&
            show(widget, Visibility::hit_test_invisible);
    }

#include "party_hud_surface.inc"
}

struct surface::Surface::State
{
    Seat seat;
    U::FWeakObjectPtr overlay, rail, press;
    std::vector<Button> buttons;
    std::vector<Edit> fields;
    std::optional<Visibility> restore_stock;
    std::optional<Vec> extent;
    std::optional<std::size_t> pending;
    Clock::time_point next_reflow{};
    double height{};
    bool bootstrap_layout{};

    bool matches(const title::Input& input) const
    {
        if (!ready_thread()) return false;
        const auto seen = title::observe(input);
        return seen && seen->ready() && seat.matches(input, *seen);
    }

    U::UObject* qualified_field(const Edit& edit) const
    {
        auto* view = overlay.Get();
        auto* widget = edit.widget.Get();
        auto* tree = object(view, STR("WidgetTree"));
        auto* canvas = root(view);
        if (!exact(view, wrapper_class) || !exact(widget, editable_class) || !tree || !exact(canvas, canvas_class) ||
            widget->GetOuterPrivate() != tree || parent(widget) != canvas || visibility(widget) != Visibility::visible ||
            widget_bit(widget, STR("/Script/UMG.Widget:GetIsEnabled")) != true) return nullptr;
        auto* mode = field<U::FBoolProperty>(widget, STR("IsPassword"));
        return mode && mode->GetPropertyValueInContainer(widget) == edit.password ? widget : nullptr;
    }

    std::span<U::UObject* const> navigation_widgets(std::array<U::UObject*, max_rows>& storage) const
    {
        std::size_t count{};
        for (const auto& field : fields) storage[count++] = field.widget.Get();
        for (const auto& button : buttons) storage[count++] = button.inner.Get();
        return std::span{storage}.first(count);
    }

    std::string_view update_layout(U::UObject* controller)
    {
        auto* view = overlay.Get();
        auto* rail_slot = rail.Get();
        if (!exact(rail_slot, canvas_slot) || !exact(view, wrapper_class)) return "layout_owner";
        const auto metrics = viewport_size(controller);
        if (!metrics.qualified) return "layout_viewport_signature";
        if (!metrics.size && (extent || bootstrap_layout)) return {};
        if (metrics.size && extent && extent->x == metrics.size->x && extent->y == metrics.size->y) return {};

        // A newly mounted viewport can report zero until its first layout pass.
        // Leave the measured extent unset so the next reflow can replace this size.
        const Vec size = metrics.size.value_or(Vec{1280, 720});

        constexpr auto width = content_width + 2 * padding;
        const auto margin = std::min({12.0, size.x / 8, size.y / 8});
        const auto scale = std::min({1.0, (size.x - 2 * margin) / width, (size.y - 2 * margin) / height});
        const auto rail_width = std::min(size.x, std::max(width * scale, size.x * .26));
        const auto x = std::max(0.0, (rail_width - width * scale) / 2);
        const auto y = std::max(margin, size.y * .59 - height * scale);
        if (!place(rail_slot, {-x / scale, -y / scale}, {rail_width / scale, size.y / scale}, -1)) return "layout_rail";
        if (!plain_struct_set(view, STR("/Script/UMG.Widget:SetRenderScale"), STR("Scale"), vector_struct, Vec{scale, scale}))
            return "layout_scale";
        if (!position_in_viewport(view, {x, y})) return "layout_position";
        extent = metrics.size;
        bootstrap_layout = !metrics.size;
        return {};
    }

    void dismiss(bool restore = true)
    {
        pending.reset();
        auto* controller = seat.controller.Get();
        auto* stock_root = seat.stock_root.Get();
        if (auto* view = overlay.Get(); live(controller) && exact(view, wrapper_class) && owning_player(view) == controller)
            no_args(view, STR("/Script/UMG.Widget:RemoveFromParent"));
        else
            for (const auto& button : buttons)
                if (live(controller) && button.attached(controller))
                    no_args(button.widget.Get(), STR("/Script/UMG.Widget:RemoveFromParent"));
        if (restore && restore_stock && live(stock_root) && root(seat.menu.Get()) == stock_root &&
            owning_player(seat.menu.Get()) == controller && visibility(stock_root) == Visibility::collapsed)
            show(stock_root, *restore_stock);
    }
};

surface::Surface::Surface() = default;
surface::Surface::~Surface() { clear(); }

bool surface::Surface::render(const title::Input& input, const Page& page)
{
    const auto reject = [this](std::string_view code) { failure = code; return false; };
    if (!ready_thread()) return reject("render_thread");
    if (page.choices.empty() || page.choices.size() > max_rows || page.fields.size() > max_rows - page.choices.size() ||
        page.heading.empty() ||
        !valid_text(page.heading, 160, true) || !valid_text(page.note, 300, true)) return reject("render_page");
    std::vector<ButtonLabel> labels;
    labels.reserve(page.choices.size());
    double choices_height = 0;
    for (std::size_t i = 0; i < page.choices.size(); ++i)
    {
        const auto& choice = page.choices[i];
        if (choice.key.empty() || choice.label.empty() || !valid_text(choice.key, 96) || !valid_text(choice.label, 120) ||
            !valid_text(choice.detail, 100) ||
            std::ranges::find(page.choices.first(i), choice.key, &Choice::key) != page.choices.begin() + i) return reject("render_choice");
        labels.push_back(format_button_label(choice));
        choices_height += labels.back().height + row_gap;
    }
    for (std::size_t i = 0; i < page.fields.size(); ++i)
    {
        const auto& field = page.fields[i];
        if (field.key.empty() || field.label.empty() || !valid_text(field.key, 96) || !valid_text(field.label, 120) ||
            !field_text(field.value) || std::ranges::find(page.choices, field.key, &Choice::key) != page.choices.end() ||
            std::ranges::find(page.fields.first(i), field.key, &Field::key) != page.fields.begin() + i) return reject("render_field");
    }

    const auto seen = title::observe(input);
    if (!seen || !seen->ready()) return reject(seen ? seen->reason : "render_stock_seat");
    auto* view_class = load_wrapper(failure);
    if (!view_class) return false;
    auto* stock_root = root(seen->menu);
    const auto reference = stock_style(seen->menu);
    const auto stock_visibility = visibility(stock_root);
    auto* callback = reference ? pressed_function(reference->button) : nullptr;
    if (!stock_root) return reject("render_stock_root");
    if (!stock_visibility) return reject("render_stock_visibility");
    if (!reference || !callback) return reject("render_stock_button");
    const bool same_seat = active && active->seat.matches(input, *seen);

    auto next = std::make_unique<State>();
    next->seat = {input.world, input.controller, seen->viewport, seen->menu, stock_root};
    next->press = callback;
    const auto heading = wrap_title_text(page.heading, 15);
    // At the stock font's line height, a reserved row per wrapped line keeps
    // confirmation notes clear of the first button even when the rail scales.
    const auto note = wrap_title_text(page.note, 27);
    const double heading_height = 14 + 35 * heading.lines;
    const double note_height = note.lines ? 10 + 23 * note.lines : 0;
    const double first = heading_height + note_height + 8;
    next->height = first + page.fields.size() * field_row_height + choices_height + padding;
    auto* view = create_widget(input.controller, view_class, failure);
    if (!view) return false;
    auto* tree = object(view, STR("WidgetTree"));
    auto* canvas = root(view);
    auto* placeholder = object(view, STR("TextBlock_Notes"));
    if (!exact(view, wrapper_class) || !exact(canvas, canvas_class) || !exact(placeholder, text_class)) return reject("wrapper_parts");
    if (!show(view, Visibility::collapsed) || !show(placeholder, Visibility::collapsed)) return reject("wrapper_visibility");
    if (!plain_struct_set(view, STR("/Script/UMG.UserWidget:SetDesiredSizeInViewport"), STR("Size"),
            vector_struct, Vec{content_width + 2 * padding, next->height})) return reject("wrapper_size");
    if (!plain_struct_set(view, STR("/Script/UMG.Widget:SetRenderTransformPivot"), STR("Pivot"), vector_struct, Vec{}))
        return reject("wrapper_pivot");
    if (!scalar_set<U::FIntProperty>(view, STR("/Script/UMG.UserWidget:AddToViewport"), STR("ZOrder"), std::int32_t{110}))
        return reject("wrapper_add_to_viewport");
    next->overlay = view;
    const auto fail = [&](std::string_view code) { next->dismiss(false); return reject(code); };
    if (widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) != true) return fail("wrapper_not_in_viewport");

    auto* rail = construct_child(tree, border_class);
    auto* divider = construct_child(tree, border_class);
    if (!rail || !divider) return fail("render_border_widget");
    if (!cover(rail, {.001f, .0006f, .0002f, .95f}) || !cover(divider, {.42f, .20f, .012f, 1.0f}))
        return fail("render_border_style");
    next->rail = attach(canvas, rail);
    if (!next->rail.Get() || !place(attach(canvas, divider), {padding, next->height - 7}, {content_width, 2}, 0))
        return fail("render_border_slot");
    if (const auto reason = label(tree, canvas, reference->label, heading.text, 27, 0, heading_height, menu_amber); !reason.empty())
        return fail(reason);
    if (note.lines)
        if (const auto reason = label(tree, canvas, reference->label, note.text, 15, heading_height, note_height, menu_note); !reason.empty())
            return fail(reason);

    double y = first;
    next->fields.reserve(page.fields.size());
    for (const auto& spec : page.fields)
    {
        auto edit = mount_field(tree, canvas, reference->label, spec, y, failure);
        if (!edit) return fail(failure);
        next->fields.push_back(std::move(*edit));
        y += field_row_height;
    }
    next->buttons.reserve(page.choices.size());
    for (std::size_t i = 0; i < page.choices.size(); ++i)
    {
        const auto& choice = page.choices[i];
        const auto avatar = mount_avatar(input.world, tree, canvas, choice.avatar, y, labels[i].height);
        auto button = mount_button(input.controller, canvas, &*reference, choice, y, failure,
                                   has_portrait_column(choice) ? avatar_column : 0.0, {}, &labels[i]);
        if (!button) return fail(failure);
        button->avatar = avatar;
        next->buttons.push_back(std::move(*button));
        y += labels[i].height + row_gap;
    }
    if (!next->matches(input)) return fail("render_seat_changed");
    if (const auto reason = next->update_layout(input.controller); !reason.empty()) return fail(reason);
    if (!show(view, Visibility::self_hit_test_invisible)) return fail("render_show");
    if (same_seat && active->restore_stock) next->restore_stock = active->restore_stock;
    else next->restore_stock = stock_visibility;
    if (!show(stock_root, Visibility::collapsed)) return fail("render_hide_stock");
    if (active) active->dismiss(!same_seat);
    active = std::move(next);
    failure = {};
    std::array<U::UObject*, max_rows> navigation_widgets{};
    link_navigation(active->navigation_widgets(navigation_widgets));
    if (const auto edit = std::ranges::find(active->fields, page.focus, &Edit::key); edit != active->fields.end())
        set_focus(edit->widget.Get(), input.controller);
    else if (const auto button = std::ranges::find(active->buttons, page.focus, &Button::key); button != active->buttons.end())
        set_focus(button->inner.Get(), input.controller);
    else if (!active->fields.empty()) set_focus(active->fields.front().widget.Get(), input.controller);
    else set_focus(active->buttons.front().inner.Get(), input.controller);
    return true;
}

bool surface::Surface::render_stock_back(const title::Input& input)
{
    const auto reject = [this](std::string_view code) { failure = code; return false; };
    if (!ready_thread()) return reject("stock_back_thread");
    const auto seen = title::observe(input);
    if (!seen || !seen->ready()) return reject(seen ? seen->reason : "stock_back_seat");
    if (active && !active->restore_stock && active->matches(input) && mounted(input)) { failure = {}; return true; }
    const auto reference = stock_style(seen->menu);
    auto* stock_root = root(seen->menu);
    auto* panel = reference ? parent(reference->button) : nullptr;
    auto* callback = reference ? pressed_function(reference->button) : nullptr;
    if (!live(stock_root) || !live(panel) || !callback || parent(object(seen->menu, STR("Button_SETTINGS"))) != panel ||
        parent(object(seen->menu, STR("Button_QUIT"))) != panel) return reject("stock_back_panel");
    auto button = mount_button(input.controller, panel, &*reference, {"modes", "Back to modes"}, {}, failure);
    if (!button) return false;

    auto next = std::make_unique<State>();
    next->seat = {input.world, input.controller, seen->viewport, seen->menu, stock_root};
    next->press = callback;
    next->buttons.push_back(std::move(*button));
    if (!next->matches(input)) { next->dismiss(); return reject("stock_back_seat_changed"); }
    if (active) active->dismiss();
    active = std::move(next);
    failure = {};
    set_focus(reference->inner, input.controller);
    return true;
}

void surface::Surface::clear()
{
    if (active && ready_thread()) active->dismiss();
    active.reset();
}

bool surface::Surface::mounted(const title::Input& input) const
{
    if (!active || !active->matches(input)) return false;
    if (active->restore_stock)
    {
        auto* view = active->overlay.Get();
        return exact(view, wrapper_class) && owning_player(view) == input.controller &&
            widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) == true &&
            visibility(view) == Visibility::self_hit_test_invisible && visibility(active->seat.stock_root.Get()) == Visibility::collapsed;
    }
    return widget_bit(active->seat.stock_root.Get(), STR("/Script/UMG.Widget:IsVisible")) == true &&
        active->buttons.front().attached(input.controller);
}

bool surface::Surface::reflow(const title::Input& input)
{
    if (!active || !ready_thread() || active->seat.world.Get() != input.world || active->seat.controller.Get() != input.controller)
        return false;
    if (!active->restore_stock) return true;
    const auto now = Clock::now();
    if (now < active->next_reflow) return true;
    active->next_reflow = now + std::chrono::milliseconds{150};
    return mounted(input) && active->update_layout(input.controller).empty();
}

bool surface::Surface::focus(const title::Input& input, std::string_view key)
{
    if (!mounted(input)) return false;
    if (const auto edit = std::ranges::find(active->fields, key, &Edit::key); edit != active->fields.end())
        return set_focus(active->qualified_field(*edit), input.controller);
    const auto button = std::ranges::find(active->buttons, key, &Button::key);
    return button != active->buttons.end() && button->enabled(input.controller) && set_focus(button->inner.Get(), input.controller);
}

bool surface::Surface::avatar_fixture(const title::Input& input, std::string_view key) const
{
    if (!mounted(input)) return false;
    const auto button = std::ranges::find(active->buttons, key, &Button::key);
    if (button == active->buttons.end()) return false;
    auto* image = button->avatar.image.Get();
    auto* texture = button->avatar.texture.Get();
    if (!exact(image, image_class) || !exact(texture, texture_class) || parent(image) != button->panel.Get() ||
        visibility(image) != Visibility::hit_test_invisible) return false;
    auto* brush = field<U::FStructProperty>(image, STR("Brush"));
    if (!struct_type(brush, STR("/Script/SlateCore.SlateBrush"))) return false;
    auto* resource = field<U::FObjectProperty>(brush->GetStruct().Get(), STR("ResourceObject"));
    auto* value = brush->ContainerPtrToValuePtr<void>(image);
    return resource && resource->GetObjectPropertyValue(resource->ContainerPtrToValuePtr<void>(value)) == texture;
}

std::optional<std::string> surface::Surface::focused(const title::Input& input) const
{
    if (!mounted(input)) return {};
    for (const auto& edit : active->fields)
        if (auto* widget = active->qualified_field(edit); widget &&
            (has_focus(widget, input.controller) || has_focus(widget, input.controller, STR("/Script/UMG.Widget:HasUserFocusedDescendants"))))
            return edit.key;
    for (const auto& button : active->buttons)
        if (button.enabled(input.controller) && has_focus(button.inner.Get(), input.controller)) return button.key;
    return {};
}

std::optional<std::vector<std::pair<std::string, std::string>>> surface::Surface::field_values(const title::Input& input) const
{
    if (!mounted(input)) return {};
    std::vector<std::pair<std::string, std::string>> values;
    values.reserve(active->fields.size());
    for (const auto& edit : active->fields)
    {
        auto* widget = active->qualified_field(edit);
        auto value = widget ? read_field(widget) : std::nullopt;
        if (!value) return {};
        values.emplace_back(edit.key, std::move(*value));
    }
    return values;
}

std::optional<std::pair<bool, bool>> surface::Surface::stock_navigation(const title::Input& input) const
{
    if (!ready_thread()) return {};
    const auto seen = title::observe(input);
    if (!seen || !seen->ready()) return {};
    auto* stock_root = root(seen->menu);
    auto* start = object(seen->menu, STR("Button_NewGame"));
    auto* instance = object(input.world, STR("OwningGameInstance"));
    auto* exists = field<U::FBoolProperty>(instance, STR("SaveFileExists"));
    auto* slot = object(instance, STR("SaveSlot_Ref"));
    if (!exact(start, button_class) || !exact(instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C")) || !exists)
        return {};
    const auto stock = widget_bit(stock_root, STR("/Script/UMG.Widget:IsVisible"));
    const auto start_visible = widget_bit(start, STR("/Script/UMG.Widget:IsVisible"));
    if (!stock || !start_visible) return {};
    const bool can_continue = *start_visible && exists->GetPropertyValueInContainer(instance) &&
        exact(slot, STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"));
    return std::pair{*stock, can_continue};
}

bool surface::Surface::capture_press(U::UObject* widget, U::UFunction* function)
{
    if (!active || !function || function != active->press.Get() || !ready_thread()) return false;
    const auto button = std::ranges::find_if(active->buttons, [widget](const Button& item) { return item.widget.Get() == widget; });
    if (button == active->buttons.end() || !button->enabled(active->seat.controller.Get())) return false;
    if (!active->pending) active->pending = static_cast<std::size_t>(button - active->buttons.begin());
    return true;
}

std::optional<std::string> surface::Surface::take_press(const title::Input& input)
{
    if (!active || !active->pending || !ready_thread()) return {};
    const auto index = *std::exchange(active->pending, {});
    if (!mounted(input) || !active->buttons[index].enabled(input.controller)) return {};
    return active->buttons[index].key;
}

bool surface::Surface::press_fixture(const title::Input& input, std::string_view key)
{
    if (!mounted(input) || active->pending) return false;
    const auto button = std::ranges::find(active->buttons, key, &Button::key);
    return button != active->buttons.end() && button->enabled(input.controller) &&
        broadcast_pressed(button->widget.Get(), button->inner.Get()) && active->pending.has_value();
}

bool surface::Surface::set_field_fixture(const title::Input& input, std::string_view key, std::string_view value)
{
    if (!fixture_flag(L"SILVERFISH_COOP_HEADLESS") || !fixture_flag(L"SILVERFISH_COOP_TITLE_FIXTURES") ||
        !mounted(input) || !field_text(value)) return false;
    const auto edit = std::ranges::find(active->fields, key, &Edit::key);
    if (edit == active->fields.end()) return false;
    auto* widget = active->qualified_field(*edit);
    return widget && write_field(widget, value) && read_field(widget) == value;
}

bool surface::Surface::navigation_fixture(const title::Input& input) const
{
    if (!fixture_flag(L"SILVERFISH_COOP_HEADLESS") || !fixture_flag(L"SILVERFISH_COOP_TITLE_FIXTURES") ||
        !mounted(input) || !active->restore_stock) return false;
    std::array<U::UObject*, max_rows> storage{};
    const auto widgets = active->navigation_widgets(storage);
    if (widgets.empty() || !std::ranges::all_of(widgets, live)) return false;
    for (std::size_t row = 0; row < widgets.size(); ++row)
    {
        auto* navigation = object(widgets[row], STR("Navigation"));
        if (!exact(navigation, navigation_class)) return false;
        const auto targets = navigation_targets(widgets, row);
        for (std::size_t direction = 0; direction < direction_fields.size(); ++direction)
        {
            auto* data = field<U::FStructProperty>(navigation, direction_fields[direction]);
            if (!struct_type(data, navigation_data)) return false;
            auto* type = data->GetStruct().Get();
            auto* value = data->ContainerPtrToValuePtr<void>(navigation);
            auto* rule = field<U::FEnumProperty>(type, STR("Rule"));
            auto* target = field<U::FWeakObjectProperty>(type, STR("Widget"));
            if (!byte_enum(rule, navigation_rule_enum) || !target || target->GetSize() != sizeof(U::FWeakObjectPtr))
                return false;
            const auto expected = targets[direction];
            const auto actual_rule = rule->GetUnderlyingProperty()->GetUnsignedIntPropertyValue(
                rule->ContainerPtrToValuePtr<void>(value));
            if (actual_rule != (expected ? explicit_navigation : stop_navigation) ||
                target->ContainerPtrToValuePtr<U::FWeakObjectPtr>(value)->Get() != expected) return false;
        }
    }
    return true;
}

bool surface::Surface::activate_stock_quit(const title::Input& input)
{
    if (!ready_thread()) return false;
    const auto seen = title::observe(input);
    if (!seen || !seen->ready()) return false;
    auto* widget = object(seen->menu, STR("Button_QUIT"));
    auto* inner = object(widget, STR("Button_63"));
    const auto reference = stock_style(seen->menu);
    return reference && exact(widget, button_class) && exact(inner, inner_button_class) && parent(widget) &&
        parent(widget) == parent(reference->button) && widget_bit(inner, STR("/Script/UMG.Widget:GetIsEnabled")) == true &&
        broadcast_pressed(widget, inner);
}

U::UObject* surface::append_stock_button(U::UObject* controller, U::UObject* anchor, std::string_view label,
    std::optional<float> font_size)
{
    if (!ready_thread() || !live(controller) || !live(anchor) || label.empty() || !valid_text(label, 128)) return nullptr;
    auto* panel = parent(anchor);
    if (!exact(panel, vertical_class) || panel->GetWorld() != controller->GetWorld()) return nullptr;
    const auto reference = button_style(anchor);
    std::string_view failure;
    const auto button = mount_button(controller, panel, reference ? &*reference : nullptr, {"", label}, {}, failure, 0., font_size);
    auto* widget = button ? button->widget.Get() : nullptr;
    if (live(widget)) place_pause_action(panel, anchor, widget);
    return widget;
}

bool surface::set_stock_button_label(U::UObject* widget, std::string_view label)
{
    if (!ready_thread() || !exact(widget, button_class) || label.empty() || !valid_text(label, 128)) return false;
    auto* label_widget = object(widget, STR("TextBlock_0"));
    return exact(label_widget, text_class) &&
        text(label_widget, native_function(label_widget, STR("/Script/UMG.TextBlock:SetText")), STR("InText"), label, true);
}

bool surface::update_stock_button(U::UObject* widget, std::string_view label, bool enabled)
{
    return ready_thread() && exact(widget, button_class) && !label.empty() && valid_text(label, 128) &&
        button_text(widget, label) &&
        scalar_set<U::FBoolProperty>(widget, STR("/Script/UMG.Widget:SetIsEnabled"), STR("bInIsEnabled"), enabled);
}

bool surface::is_stock_button_press(U::UObject* widget, U::UFunction* function, U::UObject* controller, U::UObject* anchor)
{
    if (!ready_thread() || !function || !live(controller) || !live(anchor) || function != pressed_function(widget)) return false;
    auto* panel = parent(anchor);
    return exact(panel, vertical_class) && Button{{}, widget, object(widget, STR("Button_63")), panel}.enabled(controller);
}

U::UObject* surface::show_stock_notice(U::UObject* controller, std::string_view message)
{
    if (!ready_thread() || !valid_text(message, 200, true) || message.empty()) return nullptr;
    std::string_view failure;
    auto* view = create_widget(controller, load_wrapper(failure), failure);
    if (!view) return nullptr;
    auto* notes = object(view, STR("TextBlock_Notes"));
    auto* canvas = root(view);
    auto* tree = object(view, STR("WidgetTree"));
    auto* plate = construct_child(tree, border_class);
    if (!exact(canvas, canvas_class) || !exact(notes, text_class) || !plate) return nullptr;

    constexpr Vec size{384, 130};
    Vec position{hud_left, 138};
    const auto metrics = viewport_size(controller);
    if (metrics.size)
    {
        const auto extent = *metrics.size;
        const double margin = std::min({24., extent.x / 12, extent.y / 12});
        const double scale = std::min({1., (extent.x - 2 * margin) / size.x,
            (extent.y - 2 * margin) / size.y});
        position = {margin, extent.y - size.y * scale - margin};
        if (!plain_struct_set(view, STR("/Script/UMG.Widget:SetRenderTransformPivot"), STR("Pivot"), vector_struct, Vec{}) ||
            !plain_struct_set(view, STR("/Script/UMG.Widget:SetRenderScale"), STR("Scale"), vector_struct, Vec{scale, scale}))
            return nullptr;
    }
    if (!show(notes, Visibility::collapsed) ||
        !cover(plate, {.010f, .007f, .004f, .90f}) ||
        !place(attach(canvas, plate), {}, size, 0) ||
        !label(tree, canvas, notes, message, 18.f, 12, size.y - 24).empty() ||
        !show(view, Visibility::hit_test_invisible) ||
        !plain_struct_set(view, STR("/Script/UMG.UserWidget:SetDesiredSizeInViewport"), STR("Size"), vector_struct, size) ||
        !position_in_viewport(view, position))
        return nullptr;
    (void)plain_struct_set(view, STR("/Script/UMG.UserWidget:SetColorAndOpacity"), STR("InColorAndOpacity"),
        linear_color, Color{.83f, .52f, .18f, 1.f});
    if (!scalar_set<U::FIntProperty>(view, STR("/Script/UMG.UserWidget:AddToViewport"), STR("ZOrder"), std::int32_t{31}))
        return nullptr;
    if (widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) == true) return view;
    remove_stock_notice(view);
    return nullptr;
}

U::UObject* surface::show_stock_actions(U::UObject* controller, std::string_view message,
    std::span<const std::string_view> labels, std::span<U::UObject*> buttons)
{
    return show_stock_actions(controller, message, labels, buttons, ActionPlacement::left);
}

U::UObject* surface::show_stock_actions(U::UObject* controller, std::string_view message,
    std::span<const std::string_view> labels, std::span<U::UObject*> buttons, ActionPlacement placement,
    U::UObject* style_anchor)
{
    constexpr std::size_t max_actions = 8;
    if (!ready_thread() || labels.size() != buttons.size() || labels.empty() || labels.size() > max_actions ||
        !valid_text(message, 128, true) ||
        !std::ranges::all_of(labels, [](std::string_view text) { return !text.empty() && valid_text(text, 128); }))
        return nullptr;
    std::string_view failure;
    auto* view = create_widget(controller, load_wrapper(failure), failure);
    auto* canvas = root(view);
    auto* tree = object(view, STR("WidgetTree"));
    auto* placeholder = object(view, STR("TextBlock_Notes"));
    if (!exact(canvas, canvas_class) || !exact(placeholder, text_class)) return nullptr;
    const double top = message.empty() ? 0 : 48;
    constexpr double width = content_width + 2 * padding;
    const double height = top + padding + labels.size() * (row_height + row_gap);
    const auto fail = [&]() -> U::UObject* {
        remove_stock_notice(view);
        std::ranges::fill(buttons, nullptr);
        return nullptr;
    };
    Vec position{42, 138};
    const auto style = style_anchor ? button_style(style_anchor) : std::nullopt;
    if (placement == ActionPlacement::right)
    {
        const auto metrics = viewport_size(controller);
        if (!metrics.qualified || !metrics.size || !style) return fail();
        const auto size = *metrics.size;
        const auto margin = std::min({32., size.x / 12, size.y / 12});
        const auto scale = std::min({1., (size.x - 2 * margin) / width, (size.y - 2 * margin) / height});
        position = {size.x - width * scale - margin, (size.y - height * scale) / 2};
        auto* backdrop = construct_child(tree, border_class);
        if (!backdrop || !cover(backdrop, {.006f, .004f, .002f, .95f}) ||
            !place(attach(canvas, backdrop), {0, 0}, {width, height}, -1) ||
            !plain_struct_set(view, STR("/Script/UMG.Widget:SetRenderTransformPivot"), STR("Pivot"), vector_struct, Vec{}) ||
            !plain_struct_set(view, STR("/Script/UMG.Widget:SetRenderScale"), STR("Scale"), vector_struct, Vec{scale, scale}))
            return fail();
        (void)plain_struct_set(view, STR("/Script/UMG.UserWidget:SetColorAndOpacity"), STR("InColorAndOpacity"),
            linear_color, Color{.83f, .52f, .18f, 1.f});
    }
    if (!plain_struct_set(view, STR("/Script/UMG.UserWidget:SetDesiredSizeInViewport"), STR("Size"),
            vector_struct, Vec{width, height}) ||
        !position_in_viewport(view, position) || !show(placeholder, Visibility::collapsed))
        return fail();
    if (!message.empty() &&
        !label(tree, canvas, style ? style->label : placeholder, message, 20.f, 6, top).empty())
        return fail();
    std::array<U::UObject*, max_actions> navigation{};
    for (std::size_t i = 0; i < labels.size(); ++i)
    {
        // The pause panel updates toggle labels in place. Allow for the
        // longest state even if the current label is short.
        const auto button = mount_button(controller, canvas, style ? &*style : nullptr, {"", labels[i]},
            top + i * (row_height + row_gap), failure, 0., placement == ActionPlacement::right ? 19.f : 22.f);
        if (!button) return fail();
        buttons[i] = button->widget.Get();
        navigation[i] = button->inner.Get();
    }
    const std::int32_t z_order = placement == ActionPlacement::right ? 10000 : 31;
    if (!show(view, Visibility::self_hit_test_invisible) ||
        !scalar_set<U::FIntProperty>(view, STR("/Script/UMG.UserWidget:AddToViewport"), STR("ZOrder"), z_order) ||
        widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) != true) return fail();
    link_navigation(std::span{navigation}.first(labels.size()));
    return view;
}

bool surface::focus_stock_button(U::UObject* controller, U::UObject* button)
{
    return ready_thread() && live(controller) && exact(button, button_class) && owning_player(button) == controller &&
        set_focus(object(button, STR("Button_63")), controller);
}

bool surface::is_stock_action_press(U::UObject* view, U::UObject* controller, U::UObject* button, U::UFunction* function)
{
    if (!ready_thread() || !exact(view, wrapper_class) || owning_player(view) != controller ||
        widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) != true || !function || function != pressed_function(button))
        return false;
    return Button{{}, button, object(button, STR("Button_63")), root(view)}.enabled(controller);
}

bool surface::press_stock_action_fixture(U::UObject* view, U::UObject* controller, U::UObject* button)
{
    return is_stock_action_press(view, controller, button, pressed_function(button)) &&
        broadcast_pressed(button, object(button, STR("Button_63")));
}

void surface::remove_stock_notice(U::UObject* widget)
{
    if (ready_thread() && exact(widget, wrapper_class))
        no_args(widget, STR("/Script/UMG.Widget:RemoveFromParent"));
}

namespace
{
    struct ReviveMeter
    {
        U::FWeakObjectPtr owner, view, fill_slot;
        Vec extent{};
    };
    thread_local ReviveMeter revive_meter;
}

void surface::clear_revive_meter()
{
    if (!ready_thread()) return;
    remove_stock_notice(revive_meter.view.Get());
    revive_meter = {};
}

bool surface::show_revive_meter(U::UObject* controller, double fraction)
{
    if (!ready_thread()) return false;
    auto& meter = revive_meter;
    const auto extent = live(controller) ? viewport_size(controller).size : std::nullopt;
    if (!extent || !(fraction >= 0. && fraction <= 1.))
    {
        clear_revive_meter();
        return false;
    }
    const double width = std::min(288., extent->x * .65);
    const Vec size{width + 28., 53.};
    if (meter.owner.Get() != controller || !live(meter.fill_slot.Get()) ||
        meter.extent.x != extent->x || meter.extent.y != extent->y ||
        widget_bit(meter.view.Get(), STR("/Script/UMG.Widget:IsInViewport")) != true)
    {
        clear_revive_meter();
        std::string_view failure;
        auto* view = create_widget(controller, load_wrapper(failure), failure);
        if (!view) return false;
        auto* notes = object(view, STR("TextBlock_Notes"));
        auto* canvas = root(view);
        auto* tree = object(view, STR("WidgetTree"));
        if (!exact(canvas, canvas_class) || !exact(notes, text_class) ||
            !show(notes, Visibility::collapsed)) return false;
        const auto strip = [&](Color tint, Vec at, Vec dimensions, int z) -> U::UObject* {
            auto* border = construct_child(tree, border_class);
            if (!border || !cover(border, tint)) return nullptr;
            auto* slot = attach(canvas, border);
            return slot && place(slot, at, dimensions, z) ? slot : nullptr;
        };
        if (!strip({.010f, .007f, .004f, .92f}, {}, size, 0) ||
            !strip({.22f, .14f, .055f, 1.f}, {14., 34.}, {width, 7.}, 1)) return false;
        auto* fill = strip({.95f, .57f, .10f, 1.f}, {14., 34.}, {0., 7.}, 2);
        if (!fill || !label(tree, canvas, notes, "REVIVING", 16.f, 5., 26., menu_note).empty() ||
            !show(view, Visibility::hit_test_invisible) ||
            !plain_struct_set(view, STR("/Script/UMG.UserWidget:SetDesiredSizeInViewport"), STR("Size"), vector_struct, size) ||
            !position_in_viewport(view, {(extent->x - size.x) * .5, extent->y * .64}) ||
            !scalar_set<U::FIntProperty>(view, STR("/Script/UMG.UserWidget:AddToViewport"), STR("ZOrder"), std::int32_t{37}))
            return false;
        meter = {controller, view, fill, *extent};
    }
    if (plain_struct_set(meter.fill_slot.Get(), STR("/Script/UMG.CanvasPanelSlot:SetSize"), STR("InSize"),
        vector_struct, Vec{width * fraction, 7.})) return true;
    clear_revive_meter();
    return false;
}

void surface::clear_party_hud()
{
    if (!ready_thread()) return;
    clear_party_portrait_camera();
    remove_stock_notice(party_hud.view.Get());
    party_hud = {};
}

std::array<unsigned, 3> surface::party_hud_counts()
{
    std::array<unsigned, 3> counts{};
    if (!ready_thread() || !party_hud.visible || !party_hud.view.Get()) return counts;
    for (const auto& row : party_hud.slots)
    {
        counts[0] += row.card_visible;
        counts[1] += row.card_visible && row.portrait_ready;
        counts[2] += row.marker.has_value();
    }
    return counts;
}

bool surface::party_hud_wants_rows(U::UObject* controller)
{
    if (!ready_thread()) return false;
    if (!live(controller))
    {
        clear_party_hud();
        return false;
    }
    const auto* previous = party_hud.controller.Get();
    if (previous != controller && (previous || party_hud.viewport)) clear_party_hud();
    const auto& settings = silverfish::native_session_exit_input::party_hud_preferences();
    if (!settings.enabled || (!settings.roster && !settings.markers) || menu_is_open(controller))
    {
        if (party_hud.visible)
        {
            show(party_hud.view.Get(), Visibility::collapsed);
            party_hud.visible = false;
        }
        return false;
    }
    return true;
}

// The roster changes on the session tick. Screen coordinates also change
// whenever the local camera moves, even if a teammate stands perfectly still.
void surface::advance_party_pointers(U::UWorld* world)
{
    if (!world || !ready_thread() || !party_hud.visible || !party_hud.viewport ||
        !party_hud.preferences || !party_hud.preferences->markers || !party_hud.view.Get()) return;
    auto* controller = party_hud.controller.Get();
    if (!controller || controller->GetWorld() != world) return;
    if (!update_party_pointers(controller, *party_hud.viewport, *party_hud.preferences, false)) clear_party_hud();
}

void surface::show_party_hud(U::UObject* controller, std::span<const PartyRow> rows)
{
    if (!ready_thread()) return;
    if (rows.empty() || rows.size() > party_hud.slots.size()) { clear_party_hud(); return; }
    const auto& settings = silverfish::native_session_exit_input::party_hud_preferences();
    const auto metrics = viewport_size(controller);
    if (!metrics.size) return;
    if (!party_hud.view.Get())
    {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_party_hud_mount) return;
        next_party_hud_mount = now + std::chrono::seconds{1};
        if (!mount_party_hud(controller)) { clear_party_hud(); return; }
    }
    const Vec extent = *metrics.size;
    const auto previous = party_hud.viewport;
    const bool resized = !previous || previous->x != extent.x || previous->y != extent.y;
    auto* view = party_hud.view.Get();
    if (resized && !plain_struct_set(view, STR("/Script/UMG.UserWidget:SetDesiredSizeInViewport"),
            STR("Size"), vector_struct, extent))
    {
        clear_party_hud();
        return;
    }
    const bool layout_changed = resized || party_hud.preferences != settings;
    const auto scale = party_scales[static_cast<std::size_t>(settings.size)];
    for (std::size_t index = 0; index < party_hud.slots.size(); ++index)
    {
        auto& slot = party_hud.slots[index];
        if (index < rows.size())
        {
            if (!update_party_row(slot, rows[index], index, controller, scale, layout_changed, settings))
            {
                clear_party_hud();
                return;
            }
        }
        else
        {
            slot.marker_pawn.Reset();
            if (slot.card_visible) show_party_card(slot, false, false, false);
            slot.card_visible = false;
            slot.percent = -2; // Reapply the current font size if this slot fills after a HUD scale change.
        }
    }
    if (!update_party_pointers(controller, extent, settings, layout_changed)) { clear_party_hud(); return; }
    party_hud.viewport = extent;
    party_hud.preferences = settings;
    if (!party_hud.visible)
        party_hud.visible = show(view, Visibility::hit_test_invisible);
}

U::UObject* surface::show_stock_travel_cover(U::UWorld* world, U::UObject* controller, bool opaque,
    std::string_view& failure)
{
    if (!ready_thread() || !live(world))
    {
        failure = "The guest travel viewport world is unavailable";
        return nullptr;
    }
    if (!live(controller) || controller->GetWorld() != world) controller = nullptr;
    // FadeToBlack starts its own animation when mounted. Only use it in
    // the departing world. The intervening title needs a steady blackout.
    auto* type = opaque ? load_wrapper(failure) :
        load_cooked<U::UClass>(travel_cover_class, travel_cover_asset, failure);
    auto* view = type ? create_widget(controller, type, failure, world) : nullptr;
    if (!view) return nullptr;
    if (opaque)
    {
        auto* canvas = root(view);
        auto* notes = object(view, STR("TextBlock_Notes"));
        auto* plate = construct_child(object(view, STR("WidgetTree")), border_class);
        const auto size = viewport_size(world).size;
        if (!size || !exact(canvas, canvas_class) || !exact(notes, text_class) || !plate ||
            !show(notes, Visibility::collapsed) || !cover(plate, {0.f, 0.f, 0.f, 1.f}) ||
            !place(attach(canvas, plate), {}, {size->x + 1, size->y + 1}, 0))
        {
            failure = "The replacement world cover is unavailable";
            return nullptr;
        }
    }
    else if (!exact(object(view, STR("Image_0")), STR("/Script/UMG.Image")))
    {
        failure = "The stock fade image is unavailable";
        return nullptr;
    }
    if (!show(view, Visibility::hit_test_invisible)) return nullptr;
    if (!scalar_set<U::FIntProperty>(view, STR("/Script/UMG.UserWidget:AddToViewport"), STR("ZOrder"), std::int32_t{15000}) ||
        !stock_travel_cover_mounted(view))
    {
        failure = "The stock fade did not mount in the game viewport";
        remove_stock_travel_cover(view);
        return nullptr;
    }
    return view;
}

bool surface::stock_travel_cover_mounted(U::UObject* view)
{
    return ready_thread() && (exact(view, travel_cover_class) || exact(view, wrapper_class)) &&
        widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) == true;
}

void surface::remove_stock_travel_cover(U::UObject* view)
{
    if (ready_thread() && (exact(view, travel_cover_class) || exact(view, wrapper_class)))
        no_args(view, STR("/Script/UMG.Widget:RemoveFromParent"));
}

bool surface::play_stock_travel_cue(U::UWorld* world)
{
    namespace reflect = silverfish::weather_reflection;
    if (!ready_thread() || !live(world)) return false;
    std::string_view failure;
    auto* sound = load_cooked<U::UObject>(travel_sound, travel_sound, failure);
    auto* sound_type = find<U::UClass>(STR("/Script/Engine.SoundBase"));
    auto* statics = find(STR("/Script/Engine.Default__GameplayStatics"));
    constexpr auto path = STR("/Script/Engine.GameplayStatics:SpawnSound2D");
    auto* function = find<U::UFunction>(path);
    auto* result = output<U::FObjectProperty>(function, 0x30, sizeof(void*));
    auto* audio_component = find<U::UClass>(STR("/Script/Engine.AudioComponent"));
    if (!live(sound) || !sound_type || !sound->IsA(sound_type) ||
        !function_shape(function, 9, 0x38, 0x38) ||
        !result || !audio_component || result->GetPropertyClass().Get() != audio_component)
        return false;
    reflect::Call play{statics, path, 9, function->GetParmsSize(), true};
    if (!play.object(STR("WorldContextObject"), 0, object_class) ||
        !play.object(STR("Sound"), 8, STR("/Script/Engine.SoundBase")) ||
        !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x10, 4) ||
        !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x14, 4) ||
        !play.param<U::FFloatProperty>(STR("StartTime"), 0x18, 4) ||
        !play.object(STR("ConcurrencySettings"), 0x20, STR("/Script/Engine.SoundConcurrency")) ||
        !play.set_bool(STR("bPersistAcrossLevelTransition"), 0x28, true) ||
        !play.set_bool(STR("bAutoDestroy"), 0x29, true)) return false;
    play.copy_at(0, world);
    play.copy_at(8, sound);
    play.copy_at(0x10, 1.0f);
    play.copy_at(0x14, 1.0f);
    play.invoke(statics);
    return true;
}

void surface::remove_stock_button(U::UObject* widget, U::UObject* anchor)
{
    auto* panel = ready_thread() && live(anchor) ? parent(anchor) : nullptr;
    if (exact(panel, vertical_class) && exact(widget, button_class) && parent(widget) == panel)
        no_args(widget, STR("/Script/UMG.Widget:RemoveFromParent"));
}
