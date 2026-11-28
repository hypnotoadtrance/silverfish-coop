#include "stock_creator_fixture.hpp"

#include "stock_creator.hpp"
#include "stock_guest_editor.hpp"

#include <algorithm>
#include <array>

#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace fixture = silverfish::native_stock_creator_fixture;
    namespace creator = silverfish::native_stock_creator;
    namespace guest_editor = silverfish::native_stock_guest_editor;
    using silverfish::native_save_scope::TitleResult;

    constexpr auto button_class = STR("/Game/Classes/GUI/SubWidgets/Button_Default_Widget.Button_Default_Widget_C");
    constexpr auto inner_button_class = STR("/Script/UMG.Button");
    constexpr auto switcher_class = STR("/Script/UMG.WidgetSwitcher");

    struct Action
    {
        std::string_view name;
        int before, after;
        const U::TCHAR* field;
        const U::TCHAR* callback;
        std::string_view receipt;
        bool guest_only{};
    };

    constexpr std::array actions{
        Action{"cancel", 0, -1, STR("Button_Class_2"),
            STR("BndEvt__Character_Editor_Widget_Button_Class_2_K2Node_ComponentBoundEvent_47_Pressed__DelegateSignature"),
            "stock_back_invoked"},
        Action{"preset", 0, 4, STR("Button_Class"),
            STR("BndEvt__Character_Editor_Widget_Button_Class_K2Node_ComponentBoundEvent_50_Pressed__DelegateSignature"),
            "page=4"},
        Action{"next", 4, 3, STR("Button_Next_1"),
            STR("BndEvt__Character_Editor_Widget_Button_Next_1_K2Node_ComponentBoundEvent_49_Pressed__DelegateSignature"),
            "page=3"},
        Action{"finish", 3, -1, STR("Button_Confirm"),
            STR("BndEvt__DifficultySelect_Widget_Button_Select_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"),
            "stock_finish_invoked"},
        Action{"custom", 0, 1, STR("Button_Class_1"),
            STR("BndEvt__Character_Editor_Widget_Button_Class_1_K2Node_ComponentBoundEvent_45_Pressed__DelegateSignature"),
            "page=1", true},
        Action{"guestnext", 1, 3, STR("Button_Confirm_1"),
            STR("BndEvt__Character_Editor_Widget_Button_Confirm_1_K2Node_ComponentBoundEvent_35_Pressed__DelegateSignature"),
            "page=3", true},
    };
    constexpr std::array<std::string_view, 5> page_receipts{"page=0", "page=1", "page=2", "page=3", "page=4"};

    bool flag(const wchar_t* name)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(excluded);
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() && object->GetClassPrivate()->GetPathName() == path;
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

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    template <typename Type>
    auto query(U::UObject* widget, const U::TCHAR* path, std::size_t size)
        -> std::pair<U::UFunction*, Type*>
    {
        auto* function = find<U::UFunction>(path);
        auto* owner = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
        if (!live(widget) || !live(function) || !owner || !widget->IsA(owner) || !function->GetFunc() ||
            !function->HasAnyFunctionFlags(U::FUNC_Native) || function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) ||
            function->GetNumParms() != 1 || function->GetParmsSize() != size) return {};
        auto* result = U::CastField<Type>(function->GetReturnProperty());
        if (!result || result->GetArrayDim() != 1 || result->GetOffset_Internal() || result->GetSize() != size ||
            !result->HasAllPropertyFlags(U::CPF_Parm | U::CPF_ReturnParm)) return {};
        return {function, result};
    }

    bool bit(U::UObject* widget, const U::TCHAR* path)
    {
        const auto [function, result] = query<U::FBoolProperty>(widget, path, 1);
        if (!result) return false;
        std::uint8_t value{};
        widget->ProcessEvent(function, &value);
        return result->GetPropertyValueInContainer(&value);
    }

    U::UObject* child_result(U::UObject* widget, const U::TCHAR* path, const U::TCHAR* type)
    {
        const auto [function, result] = query<U::FObjectProperty>(widget, path, sizeof(void*));
        if (!result || result->GetPropertyClass().Get() != find<U::UClass>(type)) return nullptr;
        U::UObject* value{};
        widget->ProcessEvent(function, &value);
        return live(value) ? value : nullptr;
    }

    std::optional<std::int32_t> page_index(U::UObject* widget)
    {
        const auto [function, result] = query<U::FIntProperty>(widget, STR("/Script/UMG.WidgetSwitcher:GetActiveWidgetIndex"), sizeof(std::int32_t));
        if (!result) return {};
        std::int32_t value{};
        widget->ProcessEvent(function, &value);
        return value;
    }

    bool enabled(U::UObject* widget)
    {
        return bit(widget, STR("/Script/UMG.Widget:IsVisible")) && bit(widget, STR("/Script/UMG.Widget:GetIsEnabled"));
    }
}

static TitleResult run_for(U::UWorld* world, std::string_view scope, std::string_view action, std::string_view value, bool guest)
{
    const auto reject = [](std::string_view reason) { return TitleResult{false, false, reason}; };
    if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() ||
        !flag(L"SILVERFISH_COOP_HEADLESS") || !flag(L"SILVERFISH_COOP_TITLE_FIXTURES"))
        return reject("stock_creator_fixture_unavailable");
    const auto definition = std::ranges::find(actions, action, &Action::name);
    const bool name = guest && action == "name", locked = guest && action == "locked";
    if ((definition == actions.end() && action != "observe" && !name && !locked) ||
        (definition != actions.end() && definition->guest_only && !guest) || (!name && !value.empty()))
        return reject("stock_creator_action_unavailable");

    const auto editor_for = guest ? creator::qualified_guest_editor : creator::qualified_host_editor;
    auto* editor = editor_for(world, scope);
    if (!editor) return reject("stock_creator_menu_unavailable");
    if (locked)
        return guest_editor::campaign_controls_locked(editor)
            ? TitleResult{true, false, "campaign_locked"} : reject("stock_creator_campaign_controls_unlocked");
    auto* switcher = object(editor, STR("WidgetSwitcher_0"));
    if (!exact(switcher, switcher_class)) return reject("stock_creator_switcher_unavailable");
    const auto index = page_index(switcher);
    if (!index || *index < 0 || static_cast<std::size_t>(*index) >= page_receipts.size()) return reject("stock_creator_page_unavailable");
    if (name)
    {
        if (*index != 1) return reject("stock_creator_wrong_page");
        if (!enabled(object(editor, STR("EditableTextBox_Name")))) return reject("stock_creator_name_unavailable");
        return guest_editor::set_name(editor, value)
            ? TitleResult{true, true, "name entered"} : reject("stock_creator_name_rejected");
    }
    if (definition == actions.end()) return {true, false, page_receipts[*index]};
    if (*index != definition->before) return reject("stock_creator_wrong_page");

    auto* page = child_result(switcher, STR("/Script/UMG.WidgetSwitcher:GetActiveWidget"), STR("/Script/UMG.Widget"));
    if (!page) return reject("stock_creator_active_page_unavailable");
    auto* widget = object(editor, definition->field);
    auto* inner = object(widget, STR("Button_63"));
    if (!exact(widget, button_class) || !exact(inner, inner_button_class)) return reject("stock_creator_control_class_mismatch");
    if (!enabled(widget) || !enabled(inner)) return reject("stock_creator_control_unavailable");
    const U::FName callback_name{definition->callback, U::FNAME_Find};
    auto* callback = callback_name.IsNone() ? nullptr : editor->GetFunctionByNameInChain(callback_name);
    if (!live(callback) || !callback->GetFunc()) return reject("stock_creator_callback_unavailable");
    if (callback->GetOuterPrivate() != editor->GetClassPrivate()) return reject("stock_creator_callback_owner_mismatch");
    if (callback->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native | U::FUNC_Static) || callback->GetNumParms() ||
        callback->GetParmsSize() || callback->GetReturnProperty()) return reject("stock_creator_callback_signature_mismatch");

    // The generated editor field identifies this stock action, including shared controls outside the switcher.
    // A final submission may retire the editor, so only verify in-place changes.
    editor->ProcessEvent(callback, nullptr);
    if (definition->after >= 0 && (editor_for(world, scope) != editor ||
        object(editor, STR("WidgetSwitcher_0")) != switcher || page_index(switcher) != definition->after))
        return {false, true, "stock_creator_page_did_not_change"};
    return {true, true, definition->receipt};
}

TitleResult fixture::run(U::UWorld* world, std::string_view scope, std::string_view action)
{
    return run_for(world, scope, action, {}, false);
}

TitleResult fixture::run_guest(U::UWorld* world, std::string_view scope, std::string_view action, std::string_view value)
{
    return run_for(world, scope, action, value, true);
}
