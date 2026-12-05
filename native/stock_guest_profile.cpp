#include "stock_guest_profile.hpp"
#include "content_paths.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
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
    constexpr auto customization_table =
        STR("/Game/Classes/Libraries/DataTables/CharacterCustomization_Options_DT.CharacterCustomization_Options_DT");
    constexpr auto voice_table = STR("/Game/Classes/Libraries/DataTables/Player_Vox_DT.Player_Vox_DT");
    constexpr auto traits_field = STR("PermanentEffects_42_E298D351429CF6DCAE0911A4D1EEDB00");
    constexpr auto items_field = STR("Starting_Items_30_E5CF623041C2520E535C948426AB9126");
    constexpr auto armor_field = STR("Starting_Armor_26_62DBA26E4A5E2A9843D8FB9F8A3D9B76");
    constexpr auto armor_type = STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C");
    constexpr auto voice_field = STR("VoxRef_97_E223354141E070B2E1F41F9E2CB7BD58");
    constexpr auto pitch_field = STR("Vox_Pitch_100_3439A01A4F568098E2FC93ADB75FE9D7");
    constexpr auto eye_field = STR("EyeType_83_470E782541AF25166B548AA28A834625");
    constexpr auto item_type = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto item_base = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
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
    constexpr std::array option_fields{
        AssetField{STR("Display_Animation_86_3A0001A64AF07499EF01E2A856E38CDC"), STR("/Script/Engine.AnimSequence")},
        AssetField{STR("Patch_71_0B651F4541683455D3912BAACCB36DF7"), STR("/Script/Engine.Texture")},
        AssetField{STR("Mat_Chr_Default_68_FA9429A2499A3E568FEA90A638511357"), STR("/Script/Engine.MaterialInstance")},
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
        auto* eyes = field<U::FIntProperty>(stock.type, eye_field);
        if (!eyes) return {};
        const auto value = eyes->GetPropertyValueInContainer(stock.data);
        model.append(value >= 0 && value <= 20 ? std::to_string(value) : "-");
        return model.size() <= 1280 ? std::optional{std::move(model)} : std::nullopt;
    }

    std::optional<std::string> trait_names(const Character& stock)
    {
        auto* property = field<U::FArrayProperty>(stock.type, traits_field);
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
        auto* voice = field<U::FNameProperty>(stock.type, voice_field);
        auto* pitch = field<U::FDoubleProperty>(stock.type, pitch_field);
        auto* armor = field<U::FClassProperty>(stock.type, armor_field);
        auto* armor_class = loaded<U::UClass>(armor_type);
        const auto stance = model_asset(stock, option_fields[0]);
        const auto patch = model_asset(stock, option_fields[1]);
        const auto material = model_asset(stock, option_fields[2]);
        if (!traits || !voice || !pitch || !armor || !armor_class || armor->GetMetaClass().Get() != armor_class ||
            !stance || !patch || !material) return {};
        const auto personality = RC::to_string(voice->GetPropertyValueInContainer(stock.data).ToString());
        const auto tone = pitch->GetPropertyValueInContainer(stock.data);
        if (!name_token(personality, 80) || !std::isfinite(tone) || tone < 0 || tone > 3) return {};

        const auto idle = asset_leaf(*stance, *stance && (*stance)->GetName() == STR("Idle_Unarmed") ? animation_root : idle_root);
        auto* clothing = U::Cast<U::UClass>(armor->GetObjectPropertyValue(armor->ContainerPtrToValuePtr<void>(stock.data)));
        if (clothing && !clothing->IsChildOf(armor_class)) return {};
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

    // Only load exact cooked paths already qualified by the wire or stock table.
    template <typename T>
    T* exact_asset(std::wstring_view path)
    {
        const std::wstring text{path};
        if (auto* current = loaded<T>(text.c_str()))
            return live(current) && current->GetPathName() == path ? current : nullptr;
        auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        auto* registry_type = loaded<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
        auto* registry_default = loaded<U::UObject>(STR("/Script/AssetRegistry.Default__AssetRegistryImpl"));
        constexpr auto destroying = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!object || !registry_type || object->GetClassPrivate() != registry_type ||
            (!live(object) && !(object == registry_default && !object->IsUnreachable() &&
                object->HasAnyFlags(U::RF_ClassDefaultObject) && !object->HasAnyFlags(destroying)))) return nullptr;

        auto* registry = static_cast<U::UAssetRegistry*>(object);
        auto asset = registry->GetAssetByObjectPath(U::FName{text.c_str(), U::FNAME_Add});
        if (asset.PackageName().IsNone() && path.ends_with(STR("_C")))
        {
            const auto blueprint = text.substr(0, text.size() - 2);
            asset = registry->GetAssetByObjectPath(U::FName{blueprint.c_str(), U::FNAME_Add});
        }
        if (asset.PackageName().IsNone()) return nullptr;
        U::UAssetRegistryHelpers::GetAsset(asset);
        auto* result = loaded<T>(text.c_str());
        return live(result) && result->GetPathName() == path ? result : nullptr;
    }

    std::optional<Character> table_row(const U::TCHAR* path, std::string_view key)
    {
        const auto wide = RC::to_wstring(key);
        auto* table = exact_asset<U::UDataTable>(path);
        const U::FName name{wide.c_str(), U::FNAME_Find};
        if (!table || name.IsNone() || RC::to_string(name.ToString()) != key) return {};
        auto* type = table->GetRowStruct().Get();
        auto* row = table->FindRowUnchecked(name);
        if (!type || !row) return {};
        return Character{type, row};
    }

    template <std::size_t count>
    std::optional<std::array<std::string_view, count>> split(std::string_view text, char separator)
    {
        std::array<std::string_view, count> parts{};
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto boundary = text.find(separator);
            if ((boundary == text.npos) != (index == count - 1)) return {};
            parts[index] = text.substr(0, boundary);
            if (boundary != text.npos) text.remove_prefix(boundary + 1);
        }
        return parts;
    }

    template <typename Number>
    bool read_number(std::string_view text, Number& value, Number minimum, Number maximum)
    {
        if (text.empty()) return false;
        const auto* end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && value >= minimum && value <= maximum;
    }

    struct Wire
    {
        std::string name;
        std::array<std::string_view, 10> appearance;
        std::array<std::string_view, 8> profile;
        std::vector<std::string_view> traits;
        double pitch{};
    };

    std::optional<Wire> decode(std::string_view name, std::string_view model, std::string_view profile)
    {
        auto normalized = limited_name(name);
        if (!normalized || model.empty() || model.size() > 1280 || profile.empty() || profile.size() > 1000)
            return {};
        Wire wire;
        wire.name = std::move(*normalized);
        if (model == "-") wire.appearance.fill("-");
        else if (auto fields = split<10>(model, '|')) wire.appearance = *fields;
        else return {};
        if (auto fields = split<8>(profile, '|')) wire.profile = *fields;
        else if (auto old = split<7>(profile, '|'))
        {
            std::ranges::copy(*old, wire.profile.begin());
            wire.profile.back() = "-";
        }
        else return {};
        if (!recipe_valid(wire.profile[0]) || !read_number(wire.profile[2], wire.pitch, 0.0, 3.0)) return {};
        for (auto index : {1, 3, 4, 5, 7})
            if (!name_token(wire.profile[index], 80)) return {};
        for (std::size_t index = 0; index < model_fields.size(); ++index)
        {
            const auto path = wire.appearance[index];
            if (path != "-" && canonical_mesh(path, index) != path) return {};
        }
        auto names = wire.profile[6];
        while (!names.empty())
        {
            const auto boundary = names.find(',');
            const auto trait = names.substr(0, boundary);
            if (!ascii_token(trait, 64) || wire.traits.size() >= 16) return {};
            if (std::ranges::find(wire.traits, trait) == wire.traits.end()) wire.traits.push_back(trait);
            if (boundary == names.npos) break;
            names.remove_prefix(boundary + 1);
            if (names.empty()) return {};
        }
        return wire;
    }

    template <typename Predicate>
    bool authored_map_contains(const Character& row, U::FMapProperty* property, Predicate matches)
    {
        auto* key = property ? property->GetKeyProp() : nullptr;
        auto* value = property ? property->GetValueProp() : nullptr;
        if (!key || !value || key->GetArrayDim() != 1 || value->GetArrayDim() != 1 || key->GetOffset_Internal() != 0)
            return false;
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return false;
        const auto* map = property->ContainerPtrToValuePtr<U::FScriptMap>(row.data);
        if (map->Num() < 0 || map->Num() > 256 || map->GetMaxIndex() < map->Num() || map->GetMaxIndex() > 1024)
            return false;
        for (int index = 0; index < map->GetMaxIndex(); ++index)
        {
            if (!map->IsValidIndex(index)) continue;
            const auto* pair = map->GetData(index, layout);
            if (!pair) return false;
            if (matches(pair)) return true;
        }
        return false;
    }

    U::FNameProperty* name_element(U::FArrayProperty* property)
    {
        auto* element = property ? U::CastField<U::FNameProperty>(property->GetInner()) : nullptr;
        return element && element->GetArrayDim() == 1 && element->GetSize() == sizeof(U::FName) &&
            element->GetOffset_Internal() == 0 ? element : nullptr;
    }

    bool has_trait(const Character& row, const U::TCHAR* name, const U::FName& trait)
    {
        auto* map = field<U::FMapProperty>(row.type, name);
        auto* key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
        return key && key->GetSize() == sizeof(U::FName) && authored_map_contains(row, map, [&](const void* pair) {
            return key->GetPropertyValue(pair) == trait;
        });
    }

    bool preset_trait(const Character& preset, const U::FName& value)
    {
        auto* array = field<U::FArrayProperty>(preset.type, traits_field);
        auto* element = name_element(array);
        if (!element) return false;
        U::FScriptArrayHelper traits(array, array->ContainerPtrToValuePtr<void>(preset.data));
        if (traits.Num() > 16) return false;
        for (int index = 0; index < traits.Num(); ++index)
            if (element->GetPropertyValue(traits.GetRawPtr(index)) == value) return true;
        return false;
    }

    std::wstring authored_path(std::string_view folder, std::string_view name, std::string_view suffix = {})
    {
        std::string path{folder};
        path.append(name).push_back('.');
        path.append(name).append(suffix);
        return RC::to_wstring(path);
    }

    bool set_asset(const Character& stock, const AssetField& schema, std::wstring_view path, bool clear = false,
        const U::TCHAR* exact_input_class = nullptr)
    {
        if (path.empty() && !clear) return true;
        auto* property = field<U::FObjectProperty>(stock.type, schema.key);
        auto* type = loaded<U::UClass>(schema.property_type);
        auto* input = exact_input_class ? loaded<U::UClass>(exact_input_class) : type;
        if (!property || !type || !input || property->GetSize() != sizeof(U::UObject*) ||
            property->GetPropertyClass().Get() != type) return false;
        auto* asset = path.empty() ? nullptr : exact_asset<U::UObject>(path);
        if (!path.empty() && (!asset || !asset->IsA(input) || !asset->IsA(type))) return false;
        auto* value = property->ContainerPtrToValuePtr<void>(stock.data);
        property->SetObjectPropertyValue(value, asset);
        return property->GetObjectPropertyValue(value) == asset;
    }

    bool set_color(const Character& stock, const U::TCHAR* name, std::string_view text)
    {
        if (text == "-") return true;
        const auto parts = split<4>(text, ',');
        auto* type = loaded<U::UScriptStruct>(STR("/Script/CoreUObject.LinearColor"));
        auto* property = field<U::FStructProperty>(stock.type, name);
        if (!parts || !type || !property || property->GetStruct().Get() != type) return false;
        auto* data = property->ContainerPtrToValuePtr<void>(stock.data);
        constexpr std::array channels{STR("R"), STR("G"), STR("B"), STR("A")};
        for (std::size_t index = 0; index < channels.size(); ++index)
        {
            auto* channel = field<U::FFloatProperty>(type, channels[index]);
            float value{};
            const auto encoded = (*parts)[index];
            if (!channel || encoded.size() != 7 || encoded[1] != '.' || !read_number(encoded, value, 0.0f, 8.0f))
                return false;
            channel->SetPropertyValueInContainer(data, value);
            if (channel->GetPropertyValueInContainer(data) != value) return false;
        }
        return true;
    }

    bool set_appearance(const Character& stock, const Wire& wire)
    {
        for (std::size_t index = 0; index < model_fields.size(); ++index)
        {
            const auto value = wire.appearance[index];
            const bool clear_absent = index == 1 || index == 3 || index == 4;
            const auto path = value == "-" ? std::wstring{} : RC::to_wstring(value);
            if (!set_asset(stock, model_fields[index], path, clear_absent,
                index == 5 ? STR("/Script/Engine.Texture2D") : nullptr)) return false;
        }
        for (std::size_t index = 0; index < color_fields.size(); ++index)
            if (!set_color(stock, color_fields[index], wire.appearance[index + model_fields.size()])) return false;
        if (wire.appearance.back() == "-") return true;
        auto* eyes = field<U::FIntProperty>(stock.type, eye_field);
        std::int32_t eye{};
        if (!eyes || wire.appearance.back().size() > 2 || !read_number(wire.appearance.back(), eye, 0, 20)) return false;
        eyes->SetPropertyValueInContainer(stock.data, eye);
        return eyes->GetPropertyValueInContainer(stock.data) == eye;
    }

    bool allowed_armor(const Character& options, const std::optional<Character>& preset, U::UClass* expected,
        U::UClass* base)
    {
        if (!expected) return true;
        if (preset)
        {
            auto* armor = field<U::FClassProperty>(preset->type, armor_field);
            if (armor && armor->GetMetaClass().Get() == base &&
                armor->GetObjectPropertyValue(armor->ContainerPtrToValuePtr<void>(preset->data)) == expected) return true;
        }
        auto* array = field<U::FArrayProperty>(options.type, STR("Starting_Armor_109_62DBA26E4A5E2A9843D8FB9F8A3D9B76"));
        auto* armor = array ? U::CastField<U::FClassProperty>(array->GetInner()) : nullptr;
        if (!armor || armor->GetMetaClass().Get() != base || armor->GetArrayDim() != 1 ||
            armor->GetOffset_Internal() != 0 || armor->GetSize() != sizeof(U::UObject*)) return false;
        U::FScriptArrayHelper outfits(array, array->ContainerPtrToValuePtr<void>(options.data));
        const int count = outfits.Num();
        if (count < 0 || count > 128) return false;
        for (int index = 0; index < count; ++index)
            if (armor->GetObjectPropertyValue(outfits.GetRawPtr(index)) == expected) return true;
        return false;
    }

    bool set_character(const Character& stock, const Wire& wire, const Character& options, const std::optional<Character>& preset)
    {
        if (!set_appearance(stock, wire)) return false;
        const auto& voice = wire.profile[1];
        auto* voice_slot = field<U::FNameProperty>(stock.type, voice_field);
        auto* pitch = field<U::FDoubleProperty>(stock.type, pitch_field);
        auto* armor = field<U::FClassProperty>(stock.type, armor_field);
        auto* armor_class = loaded<U::UClass>(armor_type);
        auto* traits_array = field<U::FArrayProperty>(stock.type, traits_field);
        auto* trait = name_element(traits_array);
        auto* name = field<U::FTextProperty>(stock.type, name_field);
        const auto text_size = U::FText::StaticSize();
        if (!voice_slot || !pitch || !armor || !armor_class || armor->GetMetaClass().Get() != armor_class ||
            !trait || !name || text_size <= 0 || text_size > U::FText::MaxStorageSize || name->GetSize() != text_size)
            return false;

        if (voice != "None" && voice != "-")
        {
            if (!table_row(voice_table, voice)) return false;
            const auto wide = RC::to_wstring(voice);
            const U::FName value{wide.c_str(), U::FNAME_Find};
            voice_slot->SetPropertyValueInContainer(stock.data, value);
            if (voice_slot->GetPropertyValueInContainer(stock.data) != value) return false;
        }
        pitch->SetPropertyValueInContainer(stock.data, wire.pitch);
        if (pitch->GetPropertyValueInContainer(stock.data) != wire.pitch) return false;
        const auto stance = wire.profile[3];
        const auto patch = wire.profile[5];
        const auto material = wire.profile[7];
        if ((stance != "-" && !set_asset(stock, option_fields[0],
                 authored_path(stance == "Idle_Unarmed" ? animation_root : idle_root, stance))) ||
            (patch != "-" && (!patch.starts_with("Patch_") ||
                 !set_asset(stock, option_fields[1], authored_path(texture_root, patch), false, STR("/Script/Engine.Texture2D")))) ||
            (material != "-" && !set_asset(stock, option_fields[2], authored_path(material_root, material)))) return false;
        auto* outfit = wire.profile[4] == "-" ? nullptr :
            exact_asset<U::UClass>(authored_path(armor_root, wire.profile[4], "_C"));
        if (wire.profile[4] != "-" && (!outfit || !outfit->IsChildOf(armor_class) ||
            !allowed_armor(options, preset, outfit, armor_class))) return false;
        auto* armor_value = armor->ContainerPtrToValuePtr<void>(stock.data);
        armor->SetObjectPropertyValue(armor_value, outfit);
        if (armor->GetObjectPropertyValue(armor_value) != outfit) return false;

        U::FScriptArrayHelper destination(traits_array, traits_array->ContainerPtrToValuePtr<void>(stock.data));
        destination.EmptyValues();
        std::string expected_traits;
        for (const auto effect : wire.traits)
        {
            const auto wide = RC::to_wstring(effect);
            const U::FName value{wide.c_str(), U::FNAME_Find};
            if (value.IsNone() || RC::to_string(value.ToString()) != effect ||
                (!has_trait(options, STR("Passives_Positive_160_E298D351429CF6DCAE0911A4D1EEDB00"), value) &&
                 !has_trait(options, STR("Passives_Negative_165_C3D32CC74CE1CB554D397A9D0460B056"), value) &&
                 (!preset || !preset_trait(*preset, value)))) return false;
            trait->SetPropertyValue(destination.GetRawPtr(destination.AddValue()), value);
            if (!expected_traits.empty()) expected_traits.push_back(',');
            expected_traits.append(effect);
        }
        const auto wide = RC::to_wstring(wire.name);
        const U::FText value{wide.c_str()};
        if (!value.GetTextData()) return false;
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
        value.CopyBorrowedTo(buffer.data());
        name->CopyCompleteValue(name->ContainerPtrToValuePtr<void>(stock.data), buffer.data());
        return saved_name(stock) == wire.name && trait_names(stock) == expected_traits;
    }

    std::optional<std::vector<U::UClass*>> starting_items(std::string_view recipe, const std::optional<Character>& preset)
    {
        std::vector<U::UClass*> items;
        if (recipe == "kit0") return items;
        if (recipe == "kit2" || recipe == "kit3")
        {
            const auto name = recipe == "kit3" ? "HyperRandom_GearBag_Starter" : "Random_GearBag_Starter";
            auto* bag = exact_asset<U::UClass>(authored_path("/Game/Classes/Items/", name, "_C"));
            if (!bag) return {};
            items.push_back(bag);
            return items;
        }
        U::UObject* schema{};
        const void* row{};
        const U::TCHAR* field_name{};
        if (preset)
        {
            schema = preset->type;
            row = preset->data;
            field_name = items_field;
        }
        else if (recipe == "kit1" || recipe == "kit4")
        {
            // Co-op has no per-player starting faction. Kit4 uses Basic Kit.
            auto* editor = exact_asset<U::UClass>(editor_type);
            auto* defaults = editor ? editor->GetClassDefaultObject().Get() : nullptr;
            if (!defaults || defaults->GetClassPrivate() != editor || !defaults->HasAnyFlags(U::RF_ClassDefaultObject))
                return {};
            schema = defaults;
            row = defaults;
            field_name = STR("Basic Kit");
        }
        else return {};
        auto* array = field<U::FArrayProperty>(schema, field_name);
        auto* element = array ? U::CastField<U::FClassProperty>(array->GetInner()) : nullptr;
        auto* base = loaded<U::UClass>(item_base);
        if (!element || !base || element->GetArrayDim() != 1 || element->GetOffset_Internal() != 0 ||
            element->GetSize() != sizeof(U::UObject*)) return {};
        U::FScriptArrayHelper source(array, array->ContainerPtrToValuePtr<void>(row));
        if (source.Num() < 0 || source.Num() > 32) return {};
        for (int index = 0; index < source.Num(); ++index)
        {
            auto* item = U::Cast<U::UClass>(element->GetObjectPropertyValue(source.GetRawPtr(index)));
            if (!item) continue;
            const auto path = item->GetPathName();
            // Story keys and contracts belong to the host campaign.
            if (path.contains(STR("/Key_Items/"))) continue;
            if (!live(item) || item == base || !item->IsChildOf(base) ||
                !silverfish::content_paths::item_class(std::wstring_view{path}, 512)) return {};
            items.push_back(item);
        }
        return items;
    }

    struct PropertyDeleter
    {
        U::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using Value = std::unique_ptr<void, PropertyDeleter>;

    Value copy_property(U::FProperty* property, const void* source)
    {
        Value value(property->AllocateAndInitializeValue(), {property});
        if (value) property->CopyCompleteValue(value.get(), property->ContainerPtrToValuePtr<void>(source));
        return value;
    }

    using ItemIdentity = std::array<std::int32_t, 4>;

    struct ItemFactory
    {
        U::UObject* library{};
        U::UFunction* function{};
        U::FClassProperty* kind{};
        U::FObjectProperty* context{};
        U::FStructProperty* output{};
        U::FClassProperty* item_class{};
        U::FStructProperty* guid{};
        std::array<U::FIntProperty*, 4> id{};

        bool bind(U::UObject* world_context, U::UScriptStruct* row)
        {
            library = loaded<U::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C"));
            function = loaded<U::UFunction>(
                STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:MakeDefaultItem"));
            kind = field<U::FClassProperty>(function, STR("Item_Class"));
            context = field<U::FObjectProperty>(function, STR("__WorldContext"));
            output = field<U::FStructProperty>(function, STR("Item"));
            item_class = field<U::FClassProperty>(row, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
            guid = field<U::FStructProperty>(row, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
            auto* guid_type = loaded<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
            auto* base = loaded<U::UClass>(item_base);
            if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || !function ||
                function->GetOuterPrivate() != library->GetClassPrivate() || function->GetNumParms() != 3 ||
                function->GetParmsSize() != 0x60 || function->GetReturnProperty() ||
                function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) || !kind || !context || !output ||
                kind->GetOffset_Internal() != 0 || context->GetOffset_Internal() != 8 || output->GetOffset_Internal() != 0x10 ||
                kind->GetSize() != 8 || context->GetSize() != 8 || output->GetSize() != 0x50 ||
                !kind->HasAnyPropertyFlags(U::CPF_Parm) || !context->HasAnyPropertyFlags(U::CPF_Parm) ||
                kind->HasAnyPropertyFlags(U::CPF_OutParm) || context->HasAnyPropertyFlags(U::CPF_OutParm) ||
                !output->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) || output->GetStruct().Get() != row ||
                !base || kind->GetMetaClass().Get() != base || !context->GetPropertyClass().Get() ||
                !world_context->IsA(context->GetPropertyClass().Get()) || !item_class || item_class->GetMetaClass().Get() != base ||
                !guid_type || !guid || guid->GetStruct().Get() != guid_type) return false;
            constexpr std::array names{STR("A"), STR("B"), STR("C"), STR("D")};
            for (std::size_t index = 0; index < names.size(); ++index)
            {
                id[index] = field<U::FIntProperty>(guid_type, names[index]);
                if (!id[index]) return false;
            }
            return true;
        }

        ItemIdentity identity(const void* item) const
        {
            ItemIdentity result{};
            auto* value = guid->ContainerPtrToValuePtr<void>(item);
            for (std::size_t index = 0; index < result.size(); ++index)
                result[index] = id[index]->GetPropertyValueInContainer(value);
            return result;
        }

        bool make(U::UObject* world_context, U::UClass* type, void* destination, std::vector<ItemIdentity>& identities) const
        {
            if (!live(type) || !type->IsChildOf(kind->GetMetaClass().Get())) return false;
            alignas(std::max_align_t) std::array<std::byte, 0x60> arguments{};
            output->InitializeValue_InContainer(arguments.data());
            const auto destroy = [this](std::byte* data) { output->DestroyValue_InContainer(data); };
            const std::unique_ptr<std::byte, decltype(destroy)> allocated(arguments.data(), destroy);
            kind->SetObjectPropertyValue(kind->ContainerPtrToValuePtr<void>(arguments.data()), type);
            context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(arguments.data()), world_context);
            library->ProcessEvent(function, arguments.data());
            const auto* row = output->ContainerPtrToValuePtr<void>(arguments.data());
            const auto guid = identity(row);
            if (item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(row)) != type ||
                guid == ItemIdentity{} || std::ranges::find(identities, guid) != identities.end()) return false;
            output->CopyCompleteValue(destination, row);
            if (!output->Identical(destination, row)) return false;
            identities.push_back(guid);
            return true;
        }
    };
}

std::optional<std::string> profile::character_name(U::UObject* save)
{
    const auto stock = available() ? character(save) : std::nullopt;
    return stock ? saved_name(*stock) : std::nullopt;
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

bool profile::install_fresh(U::UObject* save, U::UObject* game_instance, std::string_view name,
    std::string_view model, std::string_view choices)
{
    if (!available() || !exact(game_instance, instance_type)) return false;
    const auto destination = character(save);
    const auto wire = decode(name, model, choices);
    if (!destination || !wire || wire->profile[0] == "-") return false;
    auto* world = game_instance->GetWorld();
    auto* stock = object(game_instance, STR("SaveSlot_Ref"));
    auto* outer = save->GetOuterPrivate();
    auto* autosave = field<U::FBoolProperty>(game_instance, STR("SaveAfterTransition"));
    auto* slot = field<U::FStrProperty>(game_instance, STR("CurrentSaveSlot"));
    if (!live(world) || object(world, STR("OwningGameInstance")) != game_instance ||
        !exact(stock, save_type) || stock == save || !outer || outer->GetPathName() != STR("/Engine/Transient") ||
        !autosave || !slot) return false;
    const auto expected_autosave = autosave->GetPropertyValueInContainer(game_instance);
    const std::wstring expected_slot{*slot->GetPropertyValueInContainer(game_instance)};
    const U::FWeakObjectPtr save_ref{save}, instance_ref{game_instance}, world_ref{world}, stock_ref{stock};
    const auto still_detached = [&] {
        return save_ref.Get() == save && instance_ref.Get() == game_instance && world_ref.Get() == world &&
            stock_ref.Get() == stock && game_instance->GetWorld() == world &&
            object(game_instance, STR("SaveSlot_Ref")) == stock && object(world, STR("OwningGameInstance")) == game_instance &&
            autosave->GetPropertyValueInContainer(game_instance) == expected_autosave &&
            *slot->GetPropertyValueInContainer(game_instance) == expected_slot;
    };

    auto* character_property = field<U::FStructProperty>(save, STR("Character"));
    auto* backpack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
    auto* armor = field<U::FStructProperty>(save, STR("PlayerArmor"));
    auto* helmet = field<U::FStructProperty>(save, STR("PlayerHelmet"));
    auto* equipment = field<U::FArrayProperty>(save, STR("PlayerEquipment"));
    auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
    auto* row_type = loaded<U::UScriptStruct>(item_type);
    auto* item = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
    auto* defaults = save->GetClassPrivate()->GetClassDefaultObject().Get();
    if (!character_property || !item || !armor || !row_type || item->GetStruct().Get() != row_type ||
        armor->GetStruct().Get() != row_type || !helmet || !equipment || !selected ||
        !defaults || !defaults->HasAnyFlags(U::RF_ClassDefaultObject)) return false;
    const std::array<U::FProperty*, 3> written{character_property, backpack, armor};
    const std::array<U::FProperty*, 3> untouched{equipment, helmet, selected};
    const auto default_value = [&](U::FProperty* property) { return property->Identical_InContainer(save, defaults); };
    const auto other_gear_unchanged = [&] {
        return std::ranges::all_of(untouched, default_value);
    };
    if (!other_gear_unchanged() || !std::ranges::all_of(written, default_value)) return false;

    const auto options = table_row(customization_table, "Defaults");
    if (!options) return false;
    const auto recipe = wire->profile[0];
    const auto preset = recipe.starts_with("preset_") ? table_row(preset_table, recipe.substr(7)) : std::nullopt;
    if (recipe.starts_with("preset_") && (!preset || preset->type != destination->type)) return false;
    const auto kit = starting_items(recipe, preset);
    if (!kit || !still_detached()) return false;

    std::array<Value, 3> staged;
    for (std::size_t index = 0; index < staged.size(); ++index)
    {
        staged[index] = copy_property(written[index], save);
        if (!staged[index]) return false;
    }
    const Character player{destination->type, staged[0].get()};
    if (!set_character(player, *wire, *options, preset) || !still_detached()) return false;
    auto* outfit_field = field<U::FClassProperty>(player.type, armor_field);
    if (!outfit_field) return false;
    auto* apparel = U::Cast<U::UClass>(outfit_field->GetObjectPropertyValue(outfit_field->ContainerPtrToValuePtr<void>(player.data)));
    if (apparel || !kit->empty())
    {
        ItemFactory factory;
        if (!factory.bind(game_instance, row_type)) return false;
        std::vector<ItemIdentity> identities;
        U::FScriptArrayHelper bag(backpack, staged[1].get());
        const auto before = bag.Num();
        if (before < 0 || before > 4096 - static_cast<int>(kit->size())) return false;
        for (int index = 0; index < before; ++index)
        {
            const auto id = factory.identity(bag.GetRawPtr(index));
            if (id != ItemIdentity{}) identities.push_back(id);
        }
        if (apparel && (!factory.make(game_instance, apparel, staged[2].get(), identities) || !still_detached())) return false;
        for (auto* kind : *kit)
        {
            if (!factory.make(game_instance, kind, bag.GetRawPtr(bag.AddValue()), identities) || !still_detached())
                return false;
        }
        if (bag.Num() != before + static_cast<int>(kit->size())) return false;
    }
    if (!other_gear_unchanged() || !std::ranges::all_of(written, default_value)) return false;
    for (std::size_t index = 0; index < staged.size(); ++index)
        written[index]->CopyCompleteValue(written[index]->ContainerPtrToValuePtr<void>(save), staged[index].get());
    bool verified = still_detached() && other_gear_unchanged();
    for (std::size_t index = 0; index < staged.size(); ++index)
        verified = verified && written[index]->Identical(written[index]->ContainerPtrToValuePtr<void>(save), staged[index].get());
    if (!verified && still_detached())
        for (auto* property : written) property->CopyCompleteValue_InContainer(save, defaults);
    return verified;
}
