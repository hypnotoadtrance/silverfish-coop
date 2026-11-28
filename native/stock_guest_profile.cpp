#include "stock_guest_profile.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>

#include <Helpers/String.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace profile = silverfish::native_stock_guest_profile;
    using Choice = silverfish::native_stock_creator::GuestChoice;

    constexpr auto character_type = STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct");
    constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto editor_type = STR("/Game/Classes/GUI/Character_Editor_Widget.Character_Editor_Widget_C");
    constexpr auto editor_world = STR("/Game/Classes/Maps/CharacterSelect_Map_P.CharacterSelect_Map_P");
    constexpr auto instance_type = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto name_field = STR("Character_Name_5_326F50964910FDA86FAFF78BCA9DB92F");
    constexpr auto text_box_type = STR("/Script/UMG.EditableTextBox");
    constexpr auto row_handle_type = STR("/Script/Engine.DataTableRowHandle");
    constexpr auto preset_table = STR("/Game/Classes/Libraries/DataTables/PlayerClasses_DT.PlayerClasses_DT");
    constexpr auto kit_type = STR("/Game/Classes/GUI/SubWidgets/Setting_Selector_Widget.Setting_Selector_Widget_C");
    constexpr std::string_view model_root = "/Game/Classes/Player/PlayerAssets/HelmetMeshes/";
    constexpr std::string_view npc_root = "/Game/Classes/NPCs/NPC_Assets/";
    constexpr std::string_view texture_root = "/Game/Classes/NPCs/NPC_Assets/NPC_Materials/NPC_Textures/";
    constexpr std::string_view animation_root = "/Game/Classes/NPCs/NPC_Assets/Animations/";
    constexpr std::string_view idle_root = "/Game/Classes/NPCs/NPC_Assets/Animations/Anim_Idle/";
    constexpr std::string_view armor_root = "/Game/Classes/Armor_Items/";
    constexpr std::string_view material_root = "/Game/Classes/NPCs/NPC_Assets/NPC_Materials/";

    struct AssetField
    {
        const U::TCHAR* key;
        const U::TCHAR* property_type;
    };

    constexpr std::array model_fields{
        AssetField{STR("Mesh_Head_60_630BB776410363C64BE2C89A3F72B1C5"), STR("/Script/Engine.StaticMesh")},
        AssetField{STR("Mesh_Plumage_80_4B6C3DD94D27DEC901D6829472D5F546"), STR("/Script/Engine.StaticMesh")},
        AssetField{STR("Mesh_SK_Nude_63_AD8A03C54B40D56768EBA7AAA1E67E6D"), STR("/Script/Engine.SkeletalMesh")},
        AssetField{STR("Mesh_Tail_SM_74_4FD875FB4D8D71A94E98888810B6EA64"), STR("/Script/Engine.StaticMesh")},
        AssetField{STR("Mesh_Tail_SK_77_F2B7A1A441682020D88D3AA95D84A47E"), STR("/Script/Engine.SkeletalMesh")},
        AssetField{STR("ScalePattern_89_1A2997C4406AB83801A3CAA377A49D3A"), STR("/Script/Engine.Texture")},
    };
    constexpr std::array color_fields{
        STR("Color_Skin_53_0B756DAC41D1CF33A2BB2480770F4445"),
        STR("Color_Plumage_57_ACF2841E464A4898A5B12393FB251ADD"),
        STR("Color_Eyes_55_02AD749F4DFCA95AC2AF72B4F045099B"),
    };

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables();
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(excluded);
    }

    template <typename T>
    T* loaded(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() == loaded<U::UClass>(path);
    }

    template <typename T>
    T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* value = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* key)
    {
        auto* property = field<U::FObjectProperty>(owner, key);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    struct Character
    {
        U::UScriptStruct* type{};
        void* data{};
    };

    std::optional<Character> character(U::UObject* save)
    {
        if (!exact(save, save_type)) return {};
        auto* type = loaded<U::UScriptStruct>(character_type);
        auto* property = field<U::FStructProperty>(save, STR("Character"));
        if (!type || !property || property->GetStruct().Get() != type || property->GetSize() != type->GetStructureSize())
            return {};
        return Character{type, property->ContainerPtrToValuePtr<void>(save)};
    }

    bool ascii_token(std::string_view text, std::size_t maximum)
    {
        return !text.empty() && text.size() <= maximum && std::ranges::all_of(text, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        });
    }

    bool name_token(std::string_view text, std::size_t maximum)
    {
        return text == "-" || ascii_token(text, maximum);
    }

    bool recipe_valid(std::string_view recipe)
    {
        return recipe == "-" || (recipe.size() == 4 && recipe.starts_with("kit") && recipe[3] >= '0' && recipe[3] <= '4') ||
            (recipe.starts_with("preset_") && ascii_token(recipe.substr(7), 80));
    }

    std::string decimal(double number, int digits)
    {
        std::array<char, 32> buffer;
        const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
            number == 0 ? 0.0 : number, std::chars_format::fixed, digits);
        return error == std::errc{} ? std::string{buffer.data(), end} : std::string{};
    }

    struct AssetPath
    {
        std::string_view folder, package;
    };

    std::optional<AssetPath> cooked_path(std::string_view path, std::string_view suffix = {})
    {
        constexpr std::string_view root = "/Game/Classes/";
        if (!path.starts_with(root) || path.size() > 192) return {};
        const auto slash = path.rfind('/');
        const auto object = path.substr(slash + 1);
        const auto dot = object.find('.');
        if (dot == object.npos) return {};
        const auto package = object.substr(0, dot);
        auto export_name = object.substr(dot + 1);
        if (!export_name.ends_with(suffix)) return {};
        export_name.remove_suffix(suffix.size());
        if (!ascii_token(package, 80) || export_name != package) return {};
        const auto folder = path.substr(0, slash + 1);
        if (!std::ranges::all_of(folder.substr(root.size()), [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '/';
        })) return {};
        return AssetPath{folder, package};
    }

    std::optional<U::UObject*> model_asset(const Character& stock, const AssetField& schema)
    {
        auto* property = field<U::FObjectProperty>(stock.type, schema.key);
        auto* type = loaded<U::UClass>(schema.property_type);
        if (!type || !property || property->GetSize() != sizeof(U::UObject*) || property->GetPropertyClass().Get() != type)
            return {};
        auto* value = property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(stock.data));
        return live(value) && value->IsA(type) ? value : nullptr;
    }

    std::string_view canonical_mesh(std::string_view path, std::size_t index)
    {
        const auto parsed = cooked_path(path);
        if (!parsed) return "-";
        const auto folder = parsed->folder;
        const bool allow = index < 2 ? folder == model_root :
            (index < 5 ? folder.starts_with(npc_root) || folder == model_root : folder == texture_root);
        return allow ? path : "-";
    }

    std::optional<std::string> color(const Character& stock, const U::TCHAR* key)
    {
        auto* type = loaded<U::UScriptStruct>(STR("/Script/CoreUObject.LinearColor"));
        auto* property = field<U::FStructProperty>(stock.type, key);
        if (!type || !property || property->GetStruct().Get() != type) return {};
        auto* data = property->ContainerPtrToValuePtr<void>(stock.data);
        constexpr std::array channels{STR("R"), STR("G"), STR("B"), STR("A")};
        std::array<float, channels.size()> values;
        for (std::size_t index = 0; index < channels.size(); ++index)
        {
            auto* channel = field<U::FFloatProperty>(type, channels[index]);
            if (!channel || channel->GetSize() != sizeof(float)) return {};
            const auto value = channel->GetPropertyValueInContainer(data);
            if (!std::isfinite(value) || value < 0 || value > 8) return "-";
            values[index] = value;
        }
        if (std::ranges::all_of(values, [](float value) { return value == 0; })) return "-";
        std::string encoded;
        for (const auto value : values)
        {
            if (!encoded.empty()) encoded.push_back(',');
            encoded.append(decimal(value, 5));
        }
        return encoded;
    }

    std::optional<std::string> appearance(const Character& stock)
    {
        std::string model;
        for (std::size_t index = 0; index < model_fields.size(); ++index)
        {
            const auto asset = model_asset(stock, model_fields[index]);
            if (!asset) return {};
            const auto path = *asset ? RC::to_string((*asset)->GetPathName()) : std::string{};
            model.append(canonical_mesh(path, index)).push_back('|');
        }
        for (const auto key : color_fields)
        {
            const auto channel = color(stock, key);
            if (!channel) return {};
            model.append(*channel).push_back('|');
        }
        auto* eyes = field<U::FIntProperty>(stock.type, STR("EyeType_83_470E782541AF25166B548AA28A834625"));
        if (!eyes) return {};
        const auto value = eyes->GetPropertyValueInContainer(stock.data);
        model.append(value >= 0 && value <= 20 ? std::to_string(value) : "-");
        return model.size() <= 1280 ? std::optional{std::move(model)} : std::nullopt;
    }

    std::optional<std::string> trait_names(const Character& stock)
    {
        auto* property = field<U::FArrayProperty>(stock.type, STR("PermanentEffects_42_E298D351429CF6DCAE0911A4D1EEDB00"));
        auto* element = property ? U::CastField<U::FNameProperty>(property->GetInner()) : nullptr;
        if (!element || element->GetArrayDim() != 1 || element->GetSize() != sizeof(U::FName) ||
            element->GetOffset_Internal() != 0) return {};
        U::FScriptArrayHelper traits(property, property->ContainerPtrToValuePtr<void>(stock.data));
        if (traits.Num() < 0 || traits.Num() > 16) return {};
        std::string names;
        for (int index = 0; index < traits.Num(); ++index)
        {
            const auto effect = RC::to_string(element->GetPropertyValue(traits.GetRawPtr(index)).ToString());
            if (!ascii_token(effect, 64)) return {};
            if (!names.empty()) names.push_back(',');
            names.append(effect);
        }
        return names;
    }

    std::optional<std::string> asset_leaf(U::UObject* asset, std::string_view root, std::string_view suffix = {})
    {
        if (!live(asset)) return "-";
        const auto path = RC::to_string(asset->GetPathName());
        const auto parsed = cooked_path(path, suffix);
        if (!parsed || parsed->folder != root) return {};
        return std::string{parsed->package};
    }

    std::optional<std::string> options(const Character& stock, std::string_view recipe)
    {
        const auto traits = trait_names(stock);
        auto* voice = field<U::FNameProperty>(stock.type, STR("VoxRef_97_E223354141E070B2E1F41F9E2CB7BD58"));
        auto* pitch = field<U::FDoubleProperty>(stock.type, STR("Vox_Pitch_100_3439A01A4F568098E2FC93ADB75FE9D7"));
        auto* armor = field<U::FClassProperty>(stock.type, STR("Starting_Armor_26_62DBA26E4A5E2A9843D8FB9F8A3D9B76"));
        auto* armor_type = loaded<U::UClass>(STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C"));
        const auto stance = model_asset(stock, {STR("Display_Animation_86_3A0001A64AF07499EF01E2A856E38CDC"),
            STR("/Script/Engine.AnimSequence")});
        const auto patch = model_asset(stock, {STR("Patch_71_0B651F4541683455D3912BAACCB36DF7"), STR("/Script/Engine.Texture")});
        const auto material = model_asset(stock, {STR("Mat_Chr_Default_68_FA9429A2499A3E568FEA90A638511357"),
            STR("/Script/Engine.MaterialInstance")});
        if (!traits || !voice || !pitch || !armor || !armor_type || armor->GetMetaClass().Get() != armor_type ||
            !stance || !patch || !material) return {};
        const auto personality = RC::to_string(voice->GetPropertyValueInContainer(stock.data).ToString());
        const auto tone = pitch->GetPropertyValueInContainer(stock.data);
        if (!name_token(personality, 80) || !std::isfinite(tone) || tone < 0 || tone > 3) return {};

        const auto idle = asset_leaf(*stance, *stance && (*stance)->GetName() == STR("Idle_Unarmed") ? animation_root : idle_root);
        auto* clothing = U::Cast<U::UClass>(armor->GetObjectPropertyValue(armor->ContainerPtrToValuePtr<void>(stock.data)));
        if (clothing && !clothing->IsChildOf(armor_type)) return {};
        const auto outfit = asset_leaf(clothing, armor_root, "_C");
        const auto badge = asset_leaf(*patch, texture_root);
        const auto skin = asset_leaf(*material, material_root);
        if (!idle || !outfit || !badge) return {};

        std::string encoded{recipe};
        for (const auto& field : {personality, decimal(tone, 4), *idle, *outfit, *badge, *traits, skin.value_or("-")})
            encoded.append("|").append(field);
        return encoded.size() <= 1000 ? std::optional{std::move(encoded)} : std::nullopt;
    }

    std::optional<std::string> limited_name(std::string_view name)
    {
        constexpr std::string_view whitespace = " \t\n\r\v\f";
        const auto first = name.find_first_not_of(whitespace);
        if (first == name.npos) return {};
        name = name.substr(first, name.find_last_not_of(whitespace) - first + 1);
        if (name.size() > 256 || std::ranges::any_of(name, [](unsigned char ch) { return ch < 32 || ch == 127; }) ||
            std::ranges::count_if(name, [](unsigned char ch) { return (ch & 0xc0) != 0x80; }) > 64 ||
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0) <= 0)
            return {};
        return std::string{name};
    }

    std::optional<std::string> saved_name(const Character& stock)
    {
        auto* property = field<U::FTextProperty>(stock.type, name_field);
        const auto size = U::FText::StaticSize();
        if (!property || size <= 0 || size > U::FText::MaxStorageSize || property->GetSize() != size) return {};
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> text{};
        property->InitializeValue(text.data());
        property->CopySingleValue(text.data(), property->ContainerPtrToValuePtr<void>(stock.data));
        const auto value = U::FText::StealFromBuffer(text.data());
        return limited_name(RC::to_string(value.ToString()));
    }

    std::optional<std::string> edited_name(U::UObject* editor)
    {
        auto* box = object(editor, STR("EditableTextBox_Name"));
        auto* get = loaded<U::UFunction>(STR("/Script/UMG.EditableTextBox:GetText"));
        const auto size = U::FText::StaticSize();
        if (!exact(box, text_box_type) || !get || get->GetOuterPrivate() != box->GetClassPrivate() ||
            !get->HasAnyFunctionFlags(U::FUNC_Native) || !get->GetFunc() || get->GetNumParms() != 1 ||
            size <= 0 || size > U::FText::MaxStorageSize || get->GetParmsSize() != size) return {};
        auto* result = U::CastField<U::FTextProperty>(get->GetReturnProperty());
        if (!result || result->GetArrayDim() != 1 || result->GetSize() != size || result->GetOffset_Internal() != 0)
            return {};
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
        result->InitializeValue_InContainer(data.data());
        box->ProcessEvent(get, data.data());
        const auto value = U::FText::StealFromBuffer(data.data());
        return limited_name(RC::to_string(value.ToString()));
    }

    std::optional<std::string> starting_preset(U::UObject* editor)
    {
        auto* selected = field<U::FIntProperty>(editor, STR("Selected_Class_Index"));
        auto* property = field<U::FArrayProperty>(editor, STR("PlayerClasses"));
        auto* entry = property ? U::CastField<U::FStructProperty>(property->GetInner()) : nullptr;
        auto* type = loaded<U::UScriptStruct>(row_handle_type);
        if (!selected || !entry || !type || entry->GetArrayDim() != 1 || entry->GetStruct().Get() != type ||
            entry->GetSize() != type->GetStructureSize()) return {};
        auto* table = field<U::FObjectProperty>(type, STR("DataTable"));
        auto* row = field<U::FNameProperty>(type, STR("RowName"));
        auto* expected_table = loaded<U::UObject>(preset_table);
        if (!row || !table || !live(expected_table)) return {};
        U::FScriptArrayHelper presets(property, property->ContainerPtrToValuePtr<void>(editor));
        const auto index = selected->GetPropertyValueInContainer(editor);
        if (index < 0 || index >= presets.Num() || presets.Num() > 128) return {};
        auto* data = presets.GetRawPtr(index);
        if (table->GetObjectPropertyValue(table->ContainerPtrToValuePtr<void>(data)) != expected_table) return {};
        const auto& key = row->GetPropertyValueInContainer(data);
        const auto name = RC::to_string(key.ToString());
        if (key.IsNone() || !ascii_token(name, 80)) return {};
        return "preset_" + name;
    }

    std::optional<std::string> starting_kit(U::UObject* editor)
    {
        auto* kit = object(editor, STR("Setting_Selector_Kit"));
        auto* selection = exact(kit, kit_type) ? field<U::FIntProperty>(kit, STR("IndexOutput")) : nullptr;
        if (!selection) return {};
        const auto index = selection->GetPropertyValueInContainer(kit);
        return index >= 0 && index <= 4 ? std::optional{"kit" + std::to_string(index)} : std::nullopt;
    }
}

std::optional<Choice> profile::encode(U::UObject* save, std::string_view recipe, std::string_view confirmed_name)
{
    if (!available() || !recipe_valid(recipe)) return {};
    const auto stock = character(save);
    if (!stock) return {};
    auto model = appearance(*stock);
    auto start = options(*stock, recipe);
    if (!model || !start) return {};
    auto name = limited_name(confirmed_name);
    if (!name) name = saved_name(*stock);
    return Choice{std::move(*model), std::move(*start), name ? std::move(*name) : std::string{}};
}

std::optional<Choice> profile::capture(U::UObject* editor, U::UObject* save, Route route, std::string_view confirmed_name)
{
    if (!available() || !exact(editor, editor_type) || !exact(save, save_type)) return {};
    auto* world = editor->GetWorld();
    auto* instance = live(world) && world->GetPathName() == editor_world ? object(world, STR("OwningGameInstance")) : nullptr;
    if (!exact(instance, instance_type) || object(instance, STR("SaveSlot_Ref")) != save) return {};
    if (route == Route::stock)
    {
        auto* mode = field<U::FIntProperty>(editor, STR("Character_Mode"));
        if (!mode) return {};
        // The stock preset and custom buttons set these values before either
        // route reaches the shared confirmation page.
        const auto entered = mode->GetPropertyValueInContainer(editor);
        if (entered != 1 && entered != 2) return {};
        route = entered == 1 ? Route::preset : Route::custom;
    }
    const auto recipe = route == Route::preset ? starting_preset(editor) : starting_kit(editor);
    if (!recipe) return {};
    if (route == Route::custom && !limited_name(confirmed_name))
    {
        const auto name = edited_name(editor);
        if (name) return encode(save, *recipe, *name);
    }
    return encode(save, *recipe, confirmed_name);
}
