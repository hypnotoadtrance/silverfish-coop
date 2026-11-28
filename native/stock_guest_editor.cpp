#include "stock_guest_editor.hpp"

#include <algorithm>
#include <array>

#include <Helpers/String.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace guest = silverfish::native_stock_guest_editor;

    constexpr auto editor_class = STR("/Game/Classes/GUI/Character_Editor_Widget.Character_Editor_Widget_C");
    constexpr auto editor_world = STR("/Game/Classes/Maps/CharacterSelect_Map_P.CharacterSelect_Map_P");
    constexpr auto widget_class = STR("/Script/UMG.Widget");
    constexpr auto name_class = STR("/Script/UMG.EditableTextBox");
    constexpr auto name_field = STR("EditableTextBox_Name");
    constexpr std::array campaign_fields{
        STR("Setting_Selector_Faction"), STR("Setting_Selector_StartMap"), STR("Selector_QP_Rep"),
        STR("Selector_QP_Quest"), STR("Setting_Selector_Widget"), STR("CheckBox_BarterOnly"),
        STR("CheckBox_BoneBag"), STR("CheckBox_CombineStash"), STR("CheckBox_FailContracts"),
        STR("CheckBox_ItemsLostPerDeath"), STR("CheckBox_LockSaves"), STR("CheckBox_LootReplenish"),
        STR("CheckBox_PermaDeath"), STR("CheckBox_SaveLvlTrans"), STR("CheckBox_Shops"),
        STR("CheckBox_XP"), STR("Setting_Selector_RespawnMode"),
    };
    using CampaignControls = std::array<U::UObject*, campaign_fields.size()>;
    constexpr std::size_t name_max_bytes = 256;

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(excluded);
    }

    template <typename Type>
    Type* find(const U::TCHAR* path)
    {
        return U::Cast<Type>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    template <typename Type>
    Type* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = live(owner) ? U::CastField<Type>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    bool qualified_editor(U::UObject* editor)
    {
        if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() || !live(editor) ||
            !editor->GetClassPrivate() || editor->GetClassPrivate()->GetPathName() != editor_class) return false;
        auto* world = editor->GetWorld();
        return live(world) && world->GetPathName() == editor_world;
    }

    bool belongs_to(U::UObject* widget, U::UObject* editor)
    {
        for (int depth = 0; depth != 8 && live(widget); ++depth)
        {
            if (widget == editor) return true;
            widget = widget->GetOuterPrivate();
        }
        return false;
    }

    std::optional<CampaignControls> campaign_controls(U::UObject* editor)
    {
        if (!qualified_editor(editor)) return {};
        auto* widget_type = find<U::UClass>(widget_class);
        if (!widget_type) return {};
        CampaignControls controls{};
        for (std::size_t i = 0; i < campaign_fields.size(); ++i)
        {
            auto* property = field<U::FObjectProperty>(editor, campaign_fields[i]);
            if (!property) continue;
            auto* widget = property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(editor));
            if (!widget) continue;
            auto* type = property->GetPropertyClass().Get();
            if (!live(widget) || !type || !type->IsChildOf(widget_type) || !widget->IsA(type) || !belongs_to(widget, editor))
                return {};
            controls[i] = widget;
        }
        if (!controls[0] || !controls[1]) return {};
        return controls;
    }

    U::UObject* name_box(U::UObject* editor)
    {
        if (!qualified_editor(editor)) return nullptr;
        auto* type = find<U::UClass>(name_class);
        auto* property = field<U::FObjectProperty>(editor, name_field);
        if (!type || !property || property->GetPropertyClass().Get() != type) return nullptr;
        auto* box = property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(editor));
        return live(box) && box->GetClassPrivate() == type && belongs_to(box, editor) ? box : nullptr;
    }

    U::UFunction* unary(const U::TCHAR* path, std::size_t size)
    {
        auto* function = find<U::UFunction>(path);
        return live(function) && function->GetFunc() && function->HasAnyFunctionFlags(U::FUNC_Native) &&
            !function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) && function->GetNumParms() == 1 &&
            function->GetParmsSize() == size ? function : nullptr;
    }

    template <typename Type>
    Type* parameter(U::UFunction* function, const U::TCHAR* name, std::size_t size)
    {
        auto* input = field<Type>(function, name);
        return input && input->GetSize() == size && !input->GetOffset_Internal() && input->HasAnyPropertyFlags(U::CPF_Parm) &&
            !input->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            (!input->HasAnyPropertyFlags(U::CPF_OutParm) || input->HasAllPropertyFlags(U::CPF_ConstParm | U::CPF_ReferenceParm))
            ? input : nullptr;
    }

    template <typename Type>
    Type* result(U::UFunction* function, std::size_t size)
    {
        auto* output = function ? U::CastField<Type>(function->GetReturnProperty()) : nullptr;
        return output && output->GetArrayDim() == 1 && output->GetSize() == size && !output->GetOffset_Internal() &&
            output->HasAllPropertyFlags(U::CPF_Parm | U::CPF_ReturnParm) ? output : nullptr;
    }

    bool all_disabled(const CampaignControls& controls)
    {
        auto* get = unary(STR("/Script/UMG.Widget:GetIsEnabled"), 1);
        auto* enabled = result<U::FBoolProperty>(get, 1);
        if (!enabled) return false;
        for (auto* control : controls)
        {
            if (!control) continue;
            std::uint8_t data{};
            control->ProcessEvent(get, &data);
            if (enabled->GetPropertyValueInContainer(&data)) return false;
        }
        return true;
    }

    bool valid_name(std::string_view name)
    {
        return !name.empty() && name.size() <= name_max_bytes &&
            std::ranges::none_of(name, [](unsigned char ch) { return ch < 32 || ch == 127; }) &&
            std::ranges::count_if(name, [](unsigned char ch) { return (ch & 0xc0) != 0x80; }) <= 64 &&
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0) > 0;
    }
}

bool guest::configure(U::UObject* editor)
{
    const auto controls = campaign_controls(editor);
    if (!controls) return false;
    auto* setter = unary(STR("/Script/UMG.Widget:SetIsEnabled"), 1);
    auto* enabled = parameter<U::FBoolProperty>(setter, STR("bInIsEnabled"), 1);
    if (!enabled || !enabled->IsNativeBool() || enabled->GetByteOffset() || setter->GetReturnProperty()) return false;

    const auto size = U::FText::StaticSize();
    if (size <= 0 || size > U::FText::MaxStorageSize) return false;
    auto* set_tooltip = unary(STR("/Script/UMG.Widget:SetToolTipText"), size);
    if (!parameter<U::FTextProperty>(set_tooltip, STR("InToolTipText"), size) || set_tooltip->GetReturnProperty()) return false;
    const U::FText tooltip{STR("Controlled by the co-op host")};
    alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
    tooltip.CopyBorrowedTo(data.data());
    for (auto* control : *controls)
    {
        if (!control) continue;
        bool off = false;
        control->ProcessEvent(setter, &off);
        control->ProcessEvent(set_tooltip, data.data());
    }
    return all_disabled(*controls);
}

bool guest::campaign_controls_locked(U::UObject* editor)
{
    const auto controls = campaign_controls(editor);
    return controls && all_disabled(*controls);
}

bool guest::set_name(U::UObject* editor, std::string_view value)
{
    auto* box = name_box(editor);
    if (!box || !valid_name(value)) return false;
    const auto size = U::FText::StaticSize();
    if (size <= 0 || size > U::FText::MaxStorageSize) return false;
    auto* set = unary(STR("/Script/UMG.EditableTextBox:SetText"), size);
    if (!parameter<U::FTextProperty>(set, STR("InText"), size) || set->GetReturnProperty()) return false;
    const auto wide = RC::to_wstring(value);
    const U::FText name{wide.c_str()};
    alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
    name.CopyBorrowedTo(data.data());
    box->ProcessEvent(set, data.data());
    return read_name(editor) == value;
}

std::optional<std::string> guest::read_name(U::UObject* editor)
{
    auto* box = name_box(editor);
    if (!box) return {};
    const auto size = U::FText::StaticSize();
    if (size <= 0 || size > U::FText::MaxStorageSize) return {};
    auto* get = unary(STR("/Script/UMG.EditableTextBox:GetText"), size);
    auto* output = result<U::FTextProperty>(get, size);
    if (!output) return {};
    alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
    output->InitializeValue_InContainer(data.data());
    box->ProcessEvent(get, data.data());
    const auto value = U::FText::StealFromBuffer(data.data());
    if (!value.GetTextData()) return {};
    const auto text = value.ToFString();
    const auto length = text.Len();
    if (length <= 0 || static_cast<std::size_t>(length) > name_max_bytes) return {};
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, *text, length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0 || static_cast<std::size_t>(bytes) > name_max_bytes) return {};
    std::string name(static_cast<std::size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, *text, length, name.data(), bytes, nullptr, nullptr) != bytes ||
        !valid_name(name)) return {};
    return name;
}
